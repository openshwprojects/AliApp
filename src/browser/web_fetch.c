/* web_fetch.c: HTTP/1.1, HTTPS (BearSSL TLS 1.2 + ALPN + session cache, plus
   optional HTTPS gateway fallback), chunked transfer decoding, gzip/deflate
   decompression, cookies, local disk files, data: URIs, and about: pages.
   Zero static .bss aside from a 4-byte init guard; buffers live at WGET_PHYS. */
#include "web_fetch.h"
#include "image.h"
#include "zip.h"

#ifndef WEB_HOST
#include "hw.h"
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned long long u64;
#endif

#define WF_MAGIC        0x57464554u     /* "WFET" */
#define WF_HEAD_MAX     16384
#define WF_REQ_MAX      8192
#define WF_IO_CHUNK     4096
#define WF_COOKIES_MAX  64
#define WF_DNS_CACHE    12
#define WF_REDIRECTS    8
#define WF_IDLE_MS      8000
/* a page (not its images, scripts, styles): its server may take longer to start answering -- Firefox waits
   minutes; elektroda.pl's Akamai sometimes took longer than 8 s, and the page failed */
#define WF_DOC_IDLE_MS  20000
#define WF_CONN_MS      8000
#define WF_RAW_CAP      0x003E0000u     /* ~3.875 MB raw HTTP body */
#define WF_DEC_CAP      0x003E0000u     /* ~3.875 MB decompressed body */

/* A cookie whose name or value does not fit is not kept at all: sent back cut short it would be another
   value -- Akamai's bot cookies (_abck ~400 characters, ak_bmsc, bm_sz) came back truncated from the old
   160-character slots, and elektroda.pl's server hung up on the request that carried them.  Session tokens
   (a login's) are often this long too. */
#define WF_COOKIE_VALUE_MAX 1024
struct wf_cookie {
    u8   used;
    char domain[64];
    char path[64];
    char name[48];
    char value[WF_COOKIE_VALUE_MAX];
};

struct wf_dns_entry {
    u8   used;
    u8   ip[4];
    u32  stamp_s;
    char host[96];
};

struct wf_work {
    u32  magic;
    int  ka_conn;
    int  ka_tls;
    int  ka_check;
    u16  ka_port;
    char ka_host[96];
    char ka_tls_info[80];

    char proxy_host[64];
    u16  proxy_port;
    int  proxy_mode;
    u8  *cache_mem;                         /* the session cache (web_fetch_set_cache): its memory, 0 none */
    u32  cache_size;
    u32  cache_hits;
    int  cache_ready;                       /* emptied once since the start (RAM keeps an earlier run's) */
    char video_site[64];                    /* the Invidious server ("": WEB_VIDEO_SITE_DEFAULT) */

    int (*poll_fn)(void);
    int (*decode_poll_fn)(void);
    struct wf_cookie cookies[WF_COOKIES_MAX];
    u32  cookie_seq;
    struct wf_dns_entry dns[WF_DNS_CACHE];
    u32  dns_seq;

    char head[WF_HEAD_MAX];
    char req[WF_REQ_MAX];
    char cookie_hdr[4096];                  /* the Cookie header being built (whole cookies only) */
    char loc[WEB_URL_MAX];
    char cur_url[WEB_URL_MAX];
    char eff_url[WEB_URL_MAX];
    u8   io[WF_IO_CHUNK];
};
/* (the state ends where the raw body buffer starts: WGET_PHYS + 0x20000, wf_raw_buf) */
typedef char wf_work_fits[(sizeof(struct wf_work) <= 0x00020000u) ? 1 : -1];

#ifndef WEB_HOST
static int wf_boot_ready;
static struct wf_work *wf_state(void)
{
    struct wf_work *w = (struct wf_work *)KSEG0(WGET_PHYS);
    if (!wf_boot_ready || w->magic != WF_MAGIC) {
        u8 *p = (u8 *)w;
        for (u32 i = 0; i < sizeof(*w); i++)
            p[i] = 0;
        w->magic = WF_MAGIC;
        w->ka_conn = -1;
        wf_boot_ready = 1;
    }
    return w;
}
static u8 *wf_raw_buf(void) { return (u8 *)KSEG0(WGET_PHYS + 0x00020000u); }
static u8 *wf_dec_buf(void) { return (u8 *)KSEG0(WGET_PHYS + 0x00020000u + WF_RAW_CAP); }
#else
static struct wf_work *g_host_work;
static u8 *g_host_raw;
static struct wf_work *wf_state(void)
{
    if (!g_host_work) {
        g_host_work = (struct wf_work *)calloc(1, sizeof(struct wf_work));
        g_host_raw = (u8 *)malloc(WF_RAW_CAP);
        g_host_work->magic = WF_MAGIC;
        g_host_work->ka_conn = -1;
    }
    return g_host_work;
}
static u8 *wf_raw_buf(void) { (void)wf_state(); return g_host_raw; }
#endif

/* ---- small freestanding string helpers ---- */
static int wf_len(const char *s)
{
    int n = 0;
    if (!s)
        return 0;
    while (s[n])
        n++;
    return n;
}

static int wf_lo(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static void wf_copy(char *dst, const char *src, int cap)
{
    if (cap <= 0)
        return;
    int i = 0;
    if (src) {
        for (; src[i] && i < cap - 1; i++)
            dst[i] = src[i];
    }
    dst[i] = 0;
}

static int wf_append(char *dst, int at, int cap, const char *src)
{
    if (!src || at >= cap - 1)
        return at;
    while (*src && at < cap - 1)
        dst[at++] = *src++;
    dst[at] = 0;
    return at;
}

#ifndef WEB_HOST
static int wf_append_u32(char *dst, int at, int cap, u32 v)
{
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    while (n-- > 0 && at < cap - 1)
        dst[at++] = tmp[n];
    dst[at] = 0;
    return at;
}

/* Sec-Fetch-Site as Firefox sends it: "none" for a request nobody's page made
   (a typed address, a bookmark), else "same-origin" when the referring page
   is on the same host, "cross-site" when not (hosts compared without case;
   the scheme and port are not looked at) */
static const char *wf_fetch_site(const char *referer, const char *host)
{
    if (!referer || !referer[0])
        return "none";
    const char *p = referer;
    for (const char *q = referer; *q && *q != '/'; q++)
        if (q[0] == ':' && q[1] == '/' && q[2] == '/') {
            p = q + 3;
            break;
        }
    const char *h = host;
    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#' && *h) {
        char a = *p++, b = *h++;
        if (a >= 'A' && a <= 'Z')
            a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z')
            b = (char)(b + 32);
        if (a != b)
            return "cross-site";
    }
    int end = !*p || *p == '/' || *p == ':' || *p == '?' || *p == '#';
    return end && !*h ? "same-origin" : "cross-site";
}
#endif

static int wf_starts_ci(const char *s, const char *p)
{
    if (!s || !p)
        return 0;
    while (*p) {
        if (wf_lo((u8)*s++) != wf_lo((u8)*p++))
            return 0;
    }
    return 1;
}

static int wf_eq_ci(const char *a, const char *b)
{
    if (!a || !b)
        return a == b;
    while (*a && *b) {
        if (wf_lo((u8)*a++) != wf_lo((u8)*b++))
            return 0;
    }
    return *a == *b;
}

static int wf_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle)
        return 0;
    for (; *hay; hay++)
        if (wf_starts_ci(hay, needle))
            return 1;
    return 0;
}

static int wf_hex(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---- lifecycle & configuration ---- */
void web_fetch_close_idle(void)
{
    struct wf_work *w = wf_state();
#ifndef WEB_HOST
    if (w->ka_conn >= 0) {
        if (w->ka_tls)
            tls_end();
        tcp_close(w->ka_conn);
    }
#endif
    w->ka_conn = -1;
    w->ka_tls = 0;
    w->ka_host[0] = 0;
}

void web_fetch_init(void)
{
    (void)wf_state();
}

void web_fetch_set_poll(int (*poll_fn)(void))
{
    struct wf_work *w = wf_state();
    w->poll_fn = poll_fn;
#ifndef WEB_HOST
    tls_set_poll(poll_fn);
#endif
}

void web_fetch_set_decode_poll(int (*poll_fn)(void));
void web_fetch_set_decode_poll(int (*poll_fn)(void))
{
    wf_state()->decode_poll_fn = poll_fn;
}

void web_fetch_set_proxy(const char *host, u16 port, int mode)
{
    struct wf_work *w = wf_state();
    web_fetch_close_idle();
    wf_copy(w->proxy_host, host ? host : "", sizeof(w->proxy_host));
    w->proxy_port = port;
    w->proxy_mode = (!host || !host[0] || !port) ? WEB_PROXY_OFF : mode;
}

void web_fetch_get_proxy(char *host, int host_cap, u16 *port, int *mode)
{
    struct wf_work *w = wf_state();
    if (host)
        wf_copy(host, w->proxy_host, host_cap);
    if (port)
        *port = w->proxy_port;
    if (mode)
        *mode = w->proxy_mode;
}

void web_video_site_set(const char *host)
{
    wf_copy(wf_state()->video_site, host ? host : "", sizeof(wf_state()->video_site));
}

const char *web_video_site(void)
{
    struct wf_work *w = wf_state();
    return w->video_site[0] ? w->video_site : WEB_VIDEO_SITE_DEFAULT;
}

/* is `host` the Invidious server or one of its subdomains (its video proxy: "eu-de1.companion.<server>")? */
static int is_video_site_host(const char *host)
{
    const char *site = web_video_site();
    int hl = wf_len(host), sl = wf_len(site);
    if (hl < sl)
        return 0;
    for (int i = 0; i < sl; i++)
        if (wf_lo((u8)host[hl - sl + i]) != wf_lo((u8)site[i]))
            return 0;
    return hl == sl || host[hl - sl - 1] == '.';
}

int web_youtube_rewrite(const char *url, char *out, int cap)
{
    const char *p;
    if (wf_starts_ci(url, "https://"))
        p = url + 8;
    else if (wf_starts_ci(url, "http://"))
        p = url + 7;
    else
        return 0;
    char host[64];
    int n = 0;
    while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':') {
        if (n < (int)sizeof(host) - 1)
            host[n++] = (char)wf_lo((u8)*p);
        p++;
    }
    host[n] = 0;
    while (*p && *p != '/' && *p != '?' && *p != '#')      /* (a port) */
        p++;
    const char *h = host;
    if (wf_starts_ci(h, "www."))
        h += 4;
    else if (wf_starts_ci(h, "m."))
        h += 2;
    int is_short = wf_eq_ci(h, "youtu.be");
    if (!is_short && !wf_eq_ci(h, "youtube.com") && !wf_eq_ci(h, "youtube-nocookie.com") &&
        !wf_eq_ci(h, "music.youtube.com"))
        return 0;
    int at = wf_append(out, 0, cap, "https://");
    at = wf_append(out, at, cap, web_video_site());
    if (is_short) {                         /* youtu.be/<id>[?si=...]: the watch page */
        if (*p == '/')
            p++;
        at = wf_append(out, at, cap, "/watch?v=");
        while (*p && *p != '?' && *p != '#' && *p != '/' && at < cap - 1)
            out[at++] = *p++;
        out[at] = 0;
        return at < cap - 1;
    }
    /* the same path on the Invidious server: it has /watch, /results, /shorts, /embed, /channel, /@name,
       /playlist */
    at = wf_append(out, at, cap, *p ? p : "/");
    return at < cap - 1;
}

/* ---- the session cache: a page's styles, scripts and images, kept in the memory the browser gives ---- */
static void wf_copy_bytes(u8 * restrict dst, const u8 * restrict src, u32 n);
static u32 wf_fnv(const u8 *p, u32 n)
{
    u32 h = 2166136261u;
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}
#define WF_CACHE_ENTRIES  96
#define WF_CACHE_ITEM_MAX (512u * 1024u)
#define WF_CACHE_MS       (10u * 60u * 1000u)
struct wf_cache_entry {
    u32 hash, hash2, url_len;           /* the URL's (two hashes and its length) */
    u32 off, len;                       /* the body in the data area */
    u32 sum;                            /* its FNV-1a: checked before use -- the memory is the game players'
                                           picture buffers too (hw.h's PICTURE_PHYS) */
    u64 stamp;                          /* when it was kept (now_ms) */
    u8  valid, tls, checked;
    char type[WEB_TYPE_MAX];
    char charset[WEB_CHARSET_MAX];
};
struct wf_cache_head {
    u32 magic;
    u32 wp;                             /* the data area's next free byte (a ring: the oldest go when it wraps) */
    struct wf_cache_entry e[WF_CACHE_ENTRIES];
};
#define WF_CACHE_MAGIC (0x57434831u ^ (u32)sizeof(struct wf_cache_head))

void web_fetch_set_cache(void *mem, u32 size)
{
    struct wf_work *w = wf_state();
    w->cache_mem = (u8 *)mem;
    w->cache_size = mem && size > sizeof(struct wf_cache_head) + 65536u ? size : 0;
    if (!w->cache_size) {
        w->cache_mem = 0;
        return;
    }
    struct wf_cache_head *h = (struct wf_cache_head *)mem;
    if (!w->cache_ready || h->magic != WF_CACHE_MAGIC || h->wp > size) {    /* (the first since the start: what
                                                                               RAM kept from before is not used) */
        u8 *z = (u8 *)h;
        for (u32 i = 0; i < sizeof(*h); i++)
            z[i] = 0;
        h->magic = WF_CACHE_MAGIC;
        w->cache_ready = 1;
    }
}

u32 web_fetch_cache_hits(void)
{
    return wf_state()->cache_hits;
}

/* a request the cache answers or keeps: GET of a style, a script or an image over http(s) */
static int wf_cacheable(const struct web_request *req, const char *url)
{
    if (req->method && !wf_eq_ci(req->method, "GET"))
        return 0;
    if (!req->dest || !(wf_eq_ci(req->dest, "style") || wf_eq_ci(req->dest, "script") || wf_eq_ci(req->dest, "image")))
        return 0;
    return wf_starts_ci(url, "http://") || wf_starts_ci(url, "https://");
}

static void wf_url_hashes(const char *url, u32 *h1, u32 *h2, u32 *n)
{
    u32 a = 2166136261u, b = 5381u, k = 0;
    for (; url[k]; k++) {
        a = (a ^ (u8)url[k]) * 16777619u;
        b = b * 33u + (u8)url[k];
    }
    *h1 = a;
    *h2 = b;
    *n = k;
}

static struct wf_cache_entry *wf_cache_find(struct wf_work *w, u32 h1, u32 h2, u32 n)
{
    if (!w->cache_mem)
        return 0;
    struct wf_cache_head *h = (struct wf_cache_head *)w->cache_mem;
    u64 now = now_ms();
    for (int i = 0; i < WF_CACHE_ENTRIES; i++) {
        struct wf_cache_entry *e = &h->e[i];
        if (!e->valid || e->hash != h1 || e->hash2 != h2 || e->url_len != n)
            continue;
        if (now - e->stamp > WF_CACHE_MS || e->stamp > now) {   /* (stale, or from before a restart) */
            e->valid = 0;
            return 0;
        }
        return e;
    }
    return 0;
}

static void wf_cache_store(struct wf_work *w, u32 h1, u32 h2, u32 n, const struct web_response *resp)
{
    if (!w->cache_mem || resp->status != 200 || !resp->data || !resp->len || resp->len > WF_CACHE_ITEM_MAX)
        return;
    struct wf_cache_head *h = (struct wf_cache_head *)w->cache_mem;
    u32 base = (sizeof(*h) + 15u) & ~15u, area = w->cache_size - base;
    if (resp->len > area / 2)
        return;
    u32 at = (h->wp + 15u) & ~15u;
    if (at < base || at + resp->len > w->cache_size)
        at = base;                      /* (wrapped: from the start again) */
    int slot = -1;
    u64 oldest = ~0ull;
    for (int i = 0; i < WF_CACHE_ENTRIES; i++) {
        struct wf_cache_entry *e = &h->e[i];
        if (e->valid && e->off < at + resp->len && at < e->off + e->len)
            e->valid = 0;               /* (its bytes are about to be written over) */
        if (e->valid && e->hash == h1 && e->hash2 == h2 && e->url_len == n)
            e->valid = 0;               /* (an older copy of the same) */
        if (!e->valid) {
            if (slot < 0 || oldest)
                slot = i, oldest = 0;
        } else if (oldest && e->stamp < oldest) {
            slot = i;
            oldest = e->stamp;
        }
    }
    struct wf_cache_entry *e = &h->e[slot];
    wf_copy_bytes(w->cache_mem + at, resp->data, resp->len);
    e->sum = wf_fnv(resp->data, resp->len);
    e->hash = h1;
    e->hash2 = h2;
    e->url_len = n;
    e->off = at;
    e->len = resp->len;
    e->stamp = now_ms();
    e->tls = (u8)resp->used_tls;
    e->checked = (u8)resp->cert_checked;
    wf_copy(e->type, resp->content_type, sizeof(e->type));
    wf_copy(e->charset, resp->charset, sizeof(e->charset));
    e->valid = 1;
    h->wp = at + resp->len;
}

/* ---- URL parsing, normalization & resolution ---- */
static int is_disk_path(const char *s)
{
    if (!s || s[0] < '0' || s[0] > '9')
        return 0;
    int i = 0;
    while (s[i] >= '0' && s[i] <= '9')
        i++;
    if (s[i] == '.') {
        i++;
        while (s[i] >= '0' && s[i] <= '9')
            i++;
    }
    return s[i] == ':' && (s[i + 1] == '/' || s[i + 1] == '\\' || !s[i + 1]);
}

int web_url_encode(const char *s, char *out, int cap, int space_plus)
{
    static const char hex[] = "0123456789ABCDEF";
    int n = 0;
    if (cap <= 0)
        return 0;
    for (; s && *s; s++) {
        u8 c = (u8)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
            || c == '-' || c == '_' || c == '.' || c == '~') {
            if (n >= cap - 1) break;
            out[n++] = (char)c;
        } else if (c == ' ' && space_plus) {
            if (n >= cap - 1) break;
            out[n++] = '+';
        } else {
            if (n >= cap - 3) break;
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    out[n] = 0;
    return n;
}

void web_url_from_input(const char *input, char *out, int cap)
{
    if (cap <= 0)
        return;
    while (input && (*input == ' ' || *input == '\t'))
        input++;
    if (!input || !*input) {
        wf_copy(out, "about:home", cap);
        return;
    }
    if (wf_starts_ci(input, "http://") || wf_starts_ci(input, "https://") ||
        wf_starts_ci(input, "about:") || wf_starts_ci(input, "data:") ||
        wf_starts_ci(input, "file://")) {
        wf_copy(out, input, cap);
        return;
    }
    if (is_disk_path(input)) {
        int at = wf_append(out, 0, cap, "file:///");
        wf_append(out, at, cap, input);
        return;
    }
    /* Explicit search engine prefixes:
       - "ddg: query" or "? query" -> DuckDuckGo Lite Web Search
       - "pl: query"               -> Polish Wikipedia Search
       - "w: query" / "wiki: query"-> English Wikipedia Search */
    const char *search_base = "https://en.wikipedia.org/w/index.php?search=";
    if (input[0] == '?' && (input[1] == ' ' || input[1] != 0)) {
        input++;
        while (*input == ' ') input++;
        search_base = "https://lite.duckduckgo.com/lite/?q=";
    } else if (wf_starts_ci(input, "ddg:")) {
        input += 4;
        while (*input == ' ') input++;
        search_base = "https://lite.duckduckgo.com/lite/?q=";
    } else if (wf_starts_ci(input, "pl:")) {
        input += 3;
        while (*input == ' ') input++;
        search_base = "https://pl.wikipedia.org/w/index.php?search=";
    } else if (wf_starts_ci(input, "w:")) {
        input += 2;
        while (*input == ' ') input++;
    } else if (wf_starts_ci(input, "wiki:")) {
        input += 5;
        while (*input == ' ') input++;
    } else {
        /* Check if input looks like a domain / IP[:port][/path] rather than a search query */
        int has_space = 0, has_dot = 0, has_colon = 0, has_slash = 0;
        for (const char *p = input; *p; p++) {
            if (*p == ' ') has_space = 1;
            if (*p == '.' && p > input && p[1]) has_dot = 1;
            if (*p == ':') has_colon = 1;
            if (*p == '/') has_slash = 1;
        }
        if (!has_space && (has_dot || has_colon || wf_starts_ci(input, "localhost"))) {
            /* Plain IP addresses and localhost default to http://; domains default to https:// */
            int is_ip = 1;
            for (const char *p = input; *p && *p != ':' && *p != '/'; p++)
                if (!((*p >= '0' && *p <= '9') || *p == '.'))
                    is_ip = 0;
            const char *scheme = (is_ip || wf_starts_ci(input, "localhost")) ? "http://" : "https://";
            int at = wf_append(out, 0, cap, scheme);
            at = wf_append(out, at, cap, input);
            if (!has_slash)
                wf_append(out, at, cap, "/");
            return;
        }
        /* Default multi-word / bare query to DuckDuckGo Lite web search */
        search_base = "https://lite.duckduckgo.com/lite/?q=";
    }
    char enc[WEB_URL_MAX];
    web_url_encode(input, enc, sizeof(enc), 1);
    int at = wf_append(out, 0, cap, search_base);
    wf_append(out, at, cap, enc);
}

static int origin_end(const char *url)
{
    int i = 0;
    while (url[i] && !(url[i] == ':' && url[i + 1] == '/' && url[i + 2] == '/'))
        i++;
    if (!url[i])
        return 0;
    i += 3;
    while (url[i] && url[i] != '/' && url[i] != '?' && url[i] != '#')
        i++;
    return i;
}

/* Collapse "/./" and "/seg/../" in path portion starting at `path_start` */
static void normalize_url_path(char *url, int path_start)
{
    int q = path_start;
    while (url[q] && url[q] != '?' && url[q] != '#')
        q++;
    char tail[WEB_URL_MAX];
    wf_copy(tail, url + q, sizeof(tail));
    url[q] = 0;

    char segs[48][96];
    int nseg = 0;
    const char *p = url + path_start;
    int trailing_slash = (q > path_start && url[q - 1] == '/');
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        int k = 0;
        while (*p && *p != '/') {
            if (k < 95)
                segs[nseg][k++] = *p;
            p++;
        }
        segs[nseg][k] = 0;
        if (k == 1 && segs[nseg][0] == '.') {
            trailing_slash = 1;
            continue;
        }
        if (k == 2 && segs[nseg][0] == '.' && segs[nseg][1] == '.') {
            if (nseg > 0)
                nseg--;
            trailing_slash = 1;
            continue;
        }
        if (nseg < 47)
            nseg++;
    }
    int at = path_start;
    if (nseg == 0) {
        url[at++] = '/';
        url[at] = 0;
    } else {
        for (int i = 0; i < nseg; i++) {
            url[at++] = '/';
            at = wf_append(url, at, WEB_URL_MAX, segs[i]);
        }
        if (trailing_slash && at < WEB_URL_MAX - 1) {
            url[at++] = '/';
            url[at] = 0;
        }
    }
    wf_append(url, at, WEB_URL_MAX, tail);
}

int web_url_resolve(const char *base_url, const char *href, char *out, int cap)
{
    if (!href || cap <= 1)
        return 0;
    while (*href == ' ' || *href == '\t' || *href == '\r' || *href == '\n')
        href++;
    int hlen = wf_len(href);
    while (hlen > 0 && (href[hlen - 1] == ' ' || href[hlen - 1] == '\t' ||
                        href[hlen - 1] == '\r' || href[hlen - 1] == '\n'))
        hlen--;
    char clean[WEB_URL_MAX];
    if (hlen >= (int)sizeof(clean))
        return 0;
    for (int i = 0; i < hlen; i++)
        clean[i] = href[i];
    clean[hlen] = 0;
    href = clean;

    if (!*href) {
        wf_copy(out, base_url ? base_url : "about:blank", cap);
        return 1;
    }
    if (wf_starts_ci(href, "javascript:") || wf_starts_ci(href, "mailto:") || wf_starts_ci(href, "tel:") ||
        wf_starts_ci(href, "play:")) {     /* (play:<url>: a video for the box's player, browser.c) */
        wf_copy(out, href, cap);
        return 1;
    }
    if (wf_starts_ci(href, "http://") || wf_starts_ci(href, "https://") ||
        wf_starts_ci(href, "data:") || wf_starts_ci(href, "about:") ||
        wf_starts_ci(href, "file://")) {
        if (wf_len(href) >= cap)
            return 0;
        wf_copy(out, href, cap);
        return 1;
    }
    if (is_disk_path(href)) {
        int at = wf_append(out, 0, cap, "file:///");
        wf_append(out, at, cap, href);
        return 1;
    }
    if (!base_url || !*base_url)
        return 0;

    char tmp[WEB_URL_MAX];
    if (href[0] == '/' && href[1] == '/') {
        int i = 0;
        while (base_url[i] && base_url[i] != ':' && i < 12) {
            tmp[i] = base_url[i];
            i++;
        }
        tmp[i] = 0;
        int at = wf_append(tmp, i, sizeof(tmp), ":");
        at = wf_append(tmp, at, sizeof(tmp), href);
        wf_copy(out, tmp, cap);
        return 1;
    }
    if (href[0] == '#') {
        int i = 0;
        while (base_url[i] && base_url[i] != '#' && i < (int)sizeof(tmp) - 1) {
            tmp[i] = base_url[i];
            i++;
        }
        tmp[i] = 0;
        wf_append(tmp, i, sizeof(tmp), href);
        wf_copy(out, tmp, cap);
        return 1;
    }
    if (wf_starts_ci(base_url, "file:///")) {
        wf_copy(tmp, base_url, sizeof(tmp));
        if (href[0] == '/') {
            int colon = 8;
            while (tmp[colon] && tmp[colon] != ':')
                colon++;
            if (tmp[colon] == ':')
                tmp[colon + 1] = 0;
            wf_append(tmp, wf_len(tmp), sizeof(tmp), href);
        } else {
            int last_slash = 7;
            for (int i = 8; tmp[i] && tmp[i] != '?' && tmp[i] != '#'; i++)
                if (tmp[i] == '/' || tmp[i] == '\\')
                    last_slash = i;
            tmp[last_slash + 1] = 0;
            wf_append(tmp, last_slash + 1, sizeof(tmp), href);
        }
        wf_copy(out, tmp, cap);
        return 1;
    }

    int orig = origin_end(base_url);
    if (!orig)
        return 0;
    if (href[0] == '?') {
        int i = 0;
        while (base_url[i] && base_url[i] != '?' && base_url[i] != '#' && i < (int)sizeof(tmp) - 1) {
            tmp[i] = base_url[i];
            i++;
        }
        tmp[i] = 0;
        if (i == orig && i < (int)sizeof(tmp) - 1) {
            tmp[i++] = '/';
            tmp[i] = 0;
        }
        wf_append(tmp, i, sizeof(tmp), href);
        wf_copy(out, tmp, cap);
        return 1;
    }

    int keep = orig;
    if (href[0] != '/') {
        for (int i = orig; base_url[i] && base_url[i] != '?' && base_url[i] != '#'; i++)
            if (base_url[i] == '/')
                keep = i + 1;
    }
    int n = 0;
    for (; n < keep && n < (int)sizeof(tmp) - 2; n++)
        tmp[n] = base_url[n];
    if (href[0] != '/' && keep == orig)
        tmp[n++] = '/';
    tmp[n] = 0;
    wf_append(tmp, n, sizeof(tmp), href);
    normalize_url_path(tmp, orig);
    if (wf_len(tmp) >= cap)
        return 0;
    wf_copy(out, tmp, cap);
    return 1;
}

static int parse_http_url(const char *url, int *is_tls, char *host, int host_cap,
                          u16 *port, char *target, int target_cap)
{
    if (wf_starts_ci(url, "https://")) {
        *is_tls = 1;
        url += 8;
    } else if (wf_starts_ci(url, "http://")) {
        *is_tls = 0;
        url += 7;
    } else {
        return 0;
    }
    int n = 0;
    while (*url && *url != ':' && *url != '/' && *url != '?' && *url != '#' && n < host_cap - 1)
        host[n++] = *url++;
    host[n] = 0;
    if (!n)
        return 0;
    u32 p = *is_tls ? 443u : 80u;
    if (*url == ':') {
        url++;
        p = 0;
        int d = 0;
        while (*url >= '0' && *url <= '9' && p <= 65535u) {
            p = p * 10u + (u32)(*url++ - '0');
            d++;
        }
        if (!d || !p || p > 65535u)
            return 0;
    }
    *port = (u16)p;
    int t = 0;
    if (!*url || *url == '?' || *url == '#')
        target[t++] = '/';
    while (*url && *url != '#' && t < target_cap - 1) {
        if (*url == ' ') {
            if (t >= target_cap - 4) break;
            target[t++] = '%';
            target[t++] = '2';
            target[t++] = '0';
            url++;
        } else {
            target[t++] = *url++;
        }
    }
    target[t] = 0;
    return 1;
}

void web_url_host(const char *url, char *host, int cap)
{
    int tls = 0;
    u16 port = 0;
    char target[8];
    host[0] = 0;
    (void)parse_http_url(url, &tls, host, cap, &port, target, sizeof(target));
}

/* ---- Cookie Jar ---- */
void web_cookie_clear(void)
{
    struct wf_work *w = wf_state();
    for (int i = 0; i < WF_COOKIES_MAX; i++)
        w->cookies[i].used = 0;
}

static int domain_matches(const char *req_host, const char *cookie_dom)
{
    if (!cookie_dom[0])
        return 0;
    if (cookie_dom[0] == '.')
        cookie_dom++;
    int rl = wf_len(req_host), dl = wf_len(cookie_dom);
    if (rl == dl)
        return wf_eq_ci(req_host, cookie_dom);
    if (rl > dl && req_host[rl - dl - 1] == '.')
        return wf_eq_ci(req_host + rl - dl, cookie_dom);
    return 0;
}

void web_cookie_set(const char *url, const char *line)
{
    struct wf_work *w = wf_state();
    int tls = 0;
    u16 port = 0;
    char host[64], target[128];
    if (!parse_http_url(url, &tls, host, sizeof(host), &port, target, sizeof(target)))
        return;

    while (*line == ' ' || *line == '\t')
        line++;
    char cname[48], cval[WF_COOKIE_VALUE_MAX], cdom[64], cpath[64];
    int nk = 0, vk = 0, too_long = 0;
    while (*line && *line != '=' && *line != ';' && *line != '\r' && *line != '\n') {
        if (nk < (int)sizeof(cname) - 1)
            cname[nk++] = *line;
        else
            too_long = 1;
        line++;
    }
    cname[nk] = 0;
    if (*line != '=' || !nk)
        return;
    line++;
    while (*line && *line != ';' && *line != '\r' && *line != '\n') {
        if (vk < (int)sizeof(cval) - 1)
            cval[vk++] = *line;
        else
            too_long = 1;
        line++;
    }
    cval[vk] = 0;
    if (too_long)
        return;                                 /* (kept whole or not at all) */
    wf_copy(cdom, host, sizeof(cdom));
    wf_copy(cpath, "/", sizeof(cpath));

    int delete_cookie = 0;
    while (*line == ';') {
        line++;
        while (*line == ' ' || *line == '\t')
            line++;
        if (wf_starts_ci(line, "domain=")) {
            line += 7;
            int k = 0;
            while (*line && *line != ';' && *line != '\r' && *line != '\n' && k < (int)sizeof(cdom) - 1)
                cdom[k++] = *line++;
            cdom[k] = 0;
        } else if (wf_starts_ci(line, "path=")) {
            line += 5;
            int k = 0;
            while (*line && *line != ';' && *line != '\r' && *line != '\n' && k < (int)sizeof(cpath) - 1)
                cpath[k++] = *line++;
            cpath[k] = 0;
        } else if (wf_starts_ci(line, "max-age=0")) {
            delete_cookie = 1;
        }
        while (*line && *line != ';' && *line != '\r' && *line != '\n')
            line++;
    }
    if (!domain_matches(host, cdom))
        return;

    int slot = -1;
    for (int i = 0; i < WF_COOKIES_MAX; i++) {
        if (w->cookies[i].used && wf_eq_ci(w->cookies[i].name, cname) && wf_eq_ci(w->cookies[i].domain, cdom)) {
            slot = i;
            break;
        }
        if (!w->cookies[i].used && slot < 0)
            slot = i;
    }
    if (slot < 0)
        slot = (int)(w->cookie_seq++ % WF_COOKIES_MAX);
    if (delete_cookie) {
        w->cookies[slot].used = 0;
        return;
    }
    w->cookies[slot].used = 1;
    wf_copy(w->cookies[slot].domain, cdom, sizeof(w->cookies[slot].domain));
    wf_copy(w->cookies[slot].path, cpath, sizeof(w->cookies[slot].path));
    wf_copy(w->cookies[slot].name, cname, sizeof(w->cookies[slot].name));
    wf_copy(w->cookies[slot].value, cval, sizeof(w->cookies[slot].value));
}

int web_cookie_header(const char *url, char *out, int cap)
{
    struct wf_work *w = wf_state();
    int tls = 0;
    u16 port = 0;
    char host[64], target[192];
    out[0] = 0;
    if (!parse_http_url(url, &tls, host, sizeof(host), &port, target, sizeof(target)))
        return 0;
    int at = 0;
    for (int i = 0; i < WF_COOKIES_MAX; i++) {
        const struct wf_cookie *c = &w->cookies[i];
        if (!c->used || !domain_matches(host, c->domain))
            continue;
        int pl = wf_len(c->path);
        if (pl > 1 && !wf_starts_ci(target, c->path))
            continue;
        if (at + 2 + wf_len(c->name) + 1 + wf_len(c->value) >= cap)
            continue;                           /* (whole cookies only) */
        if (at > 0)
            at = wf_append(out, at, cap, "; ");
        at = wf_append(out, at, cap, c->name);
        at = wf_append(out, at, cap, "=");
        at = wf_append(out, at, cap, c->value);
    }
    return at;
}

/* ---- Built-in about: pages & data: / file: handlers ---- */
static const char about_home_html[] =
    "<!doctype html><html><head><meta charset='utf-8'><title>AliBrowser Home</title>"
    "<style>"
    "body{background:#f4f6fb;color:#1b2434;font-family:sans-serif;margin:0;padding:0}"
    ".hero{background:#183472;color:#ffffff;padding:18px 28px;border-bottom:3px solid #4d84f0}"
    ".hero h1{margin:0 0 4px 0;font-size:24px;color:#ffffff}"
    ".hero p{margin:0;color:#bfd4ff;font-size:14px}"
    ".wrap{padding:18px 28px}"
    ".search{background:#ffffff;border:1px solid #cbd5e8;border-radius:8px;padding:12px 16px;margin-bottom:16px}"
    ".grid{display:flex;flex-wrap:wrap;gap:12px}"
    ".card{background:#ffffff;border:1px solid #d0daec;border-radius:8px;padding:12px 16px;width:270px}"
    ".card h3{margin:0 0 6px 0;font-size:16px;color:#183472}"
    ".card p{margin:0 0 8px 0;font-size:13px;color:#526078}"
    "a{color:#1d56c9;text-decoration:none;font-weight:bold}"
    "</style></head><body>"
    "<div class='hero'><h1>AliBrowser on ALi S3811</h1>"
    "<p>HTTPS (TLS 1.2 BearSSL + Mozilla Root CAs) &middot; HTML5 &middot; CSS Flexbox/Tables &middot; JavaScript &amp; Canvas</p></div>"
    "<div class='wrap'>"
    "<div class='search'><form action='https://lite.duckduckgo.com/lite/' method='POST' style='margin-bottom:8px'>"
    "<b>Web Search: </b> "
    "<input type='text' name='q' size='30' placeholder='Search the web (DuckDuckGo)...'> "
    "<input type='submit' value='Search Web'></form>"
    "<form action='https://pl.wikipedia.org/w/index.php' method='GET'>"
    "<b>Wikipedia PL: </b> "
    "<input type='text' name='search' size='30' placeholder='Szukaj w polskiej Wikipedii...'> "
    "<input type='submit' value='Szukaj'></form></div>"
    "<div class='grid'>"
    "<div class='card'><h3>Interactive JS &amp; Canvas Lab</h3><p>Test DOM events, scripts, calculator, todo list &amp; 2D Canvas live on S3811.</p><a href='about:demo'>Open JS Lab &rarr;</a></div>"
    "<div class='card'><h3>Wikipedia</h3><p>Free encyclopedia over HTTPS with images, tables &amp; search.</p><a href='https://en.wikipedia.org/wiki/Main_Page'>English</a> &middot; <a href='https://pl.wikipedia.org/wiki/Polska'>Polska</a></div>"
    "<div class='card'><h3>Polskie Portale</h3><p>Polish news, tech &amp; community portals over TLS 1.2 HTTPS.</p><a href='https://www.wp.pl/'>WP.pl</a> &middot; <a href='https://www.o2.pl/'>o2.pl</a> &middot; <a href='https://wiadomosci.onet.pl/'>Onet</a></div>"
    "<div class='card'><h3>Hacker News &amp; Tech</h3><p>Tech news, discussions and computing links over HTTPS.</p><a href='https://news.ycombinator.com/'>Hacker News</a> &middot; <a href='https://lobste.rs/'>lobste.rs</a></div>"
    "<div class='card'><h3>NPR &amp; CNN Lite</h3><p>Clean fast world news headlines over HTTPS.</p><a href='https://text.npr.org/'>NPR Text</a> &middot; <a href='https://lite.cnn.com/'>CNN Lite</a></div>"
    "<div class='card'><h3>M3801 Box &amp; Search</h3><p>Web search &amp; browser keyboard/remote shortcuts.</p><a href='https://lite.duckduckgo.com/lite/'>DuckDuckGo</a> &middot; <a href='about:help'>Help &rarr;</a></div>"
    "</div></div></body></html>";

static const char about_help_html[] =
    "<!doctype html><html><head><meta charset='utf-8'><title>AliBrowser Help</title>"
    "<style>body{background:#fff;color:#1c2331;font-family:sans-serif;padding:20px 32px}"
    "h1{color:#183472;border-bottom:2px solid #d4def0;padding-bottom:8px}"
    "table{border-collapse:collapse;width:100%;margin-top:12px}"
    "th,td{border:1px solid #d4def0;padding:8px 12px;text-align:left}"
    "th{background:#eef3fc;color:#183472}</style></head><body>"
    "<h1>AliBrowser Shortcuts</h1>"
    "<p><a href='about:home'>&larr; Home</a> &middot; <a href='about:demo'>JS Lab &rarr;</a></p>"
    "<table><tr><th>Input</th><th>Action</th></tr>"
    "<tr><td>Mouse / Wheel</td><td>Click links/buttons/inputs/toolbar; wheel or drag scrollbar</td></tr>"
    "<tr><td>Tab / Enter</td><td>Cycle focus &amp; activate link, button, or form</td></tr>"
    "<tr><td>Ctrl+L / F6 / /</td><td>Focus URL / search bar</td></tr>"
    "<tr><td>Alt+Left / Right</td><td>Back / Forward in history</td></tr>"
    "<tr><td>F5 / F12</td><td>Reload page / Toggle JS Console</td></tr>"
    "<tr><td>IR Remote</td><td>Arrows, OK, PAGE+/-, MENU URL bar, EXIT quit</td></tr>"
    "<tr><td>Esc / Ctrl+Q</td><td>Exit to M3801 console</td></tr>"
    "</table></body></html>";

static const char about_demo_html[] =
    "<!doctype html><html><head><meta charset='utf-8'><title>JS &amp; Canvas Lab</title>"
    "<style>body{background:#f2f5fb;color:#1a2233;font-family:sans-serif;margin:0;padding:16px 24px}"
    "h1{margin:0 0 8px;color:#183472;font-size:22px}.row{display:flex;flex-wrap:wrap;gap:14px;margin-top:10px}"
    ".box{background:#fff;border:1px solid #cad5ea;border-radius:8px;padding:12px 16px;width:360px}"
    "button{background:#2356c4;color:#fff;border:1px solid #183e94;border-radius:5px;padding:5px 12px;margin:2px}"
    "input{border:1px solid #9ab0d6;border-radius:4px;padding:4px 8px}#out{font-weight:bold;color:#0e6b38;margin-left:8px}"
    "</style></head><body><h1>S3811 JavaScript, Events &amp; Canvas Lab</h1>"
    "<p><a href='about:home'>&larr; Home</a> &middot; Live DOM &amp; 2D Canvas test</p><div class='row'>"
    "<div class='box'><h3>1. Counter &amp; Calc</h3>"
    "<p><button id='decBtn'>-1</button> <button id='incBtn'>+1</button> <button id='dblBtn'>x2</button> Count: <span id='cnt'>0</span></p>"
    "<p><input type='text' id='expr' value='6 * 7 + 8' size='14'> <button id='calcBtn'>Compute</button><span id='out'>= 50</span></p></div>"
    "<div class='box'><h3>2. Todo List</h3>"
    "<p><input type='text' id='todoIn' placeholder='New task...' size='18'> <button id='addBtn'>Add</button></p>"
    "<ul id='todoList'><li>Boot ALi S3811</li><li>Verify TLS 1.2 HTTPS</li></ul></div>"
    "<div class='box'><h3>3. 2D Canvas</h3><canvas id='cv' width='320' height='150'></canvas>"
    "<p><button id='drawBtn'>Next Pattern</button> <span id='cvInfo'>Pattern 1</span></p></div></div>"
    "<script>"
    "let count=0,mode=0;const cntEl=document.getElementById('cnt');"
    "document.getElementById('incBtn').addEventListener('click',()=>{count++;cntEl.textContent=String(count);});"
    "document.getElementById('decBtn').addEventListener('click',()=>{count--;cntEl.textContent=String(count);});"
    "document.getElementById('dblBtn').addEventListener('click',()=>{count=count?count*2:2;cntEl.textContent=String(count);});"
    "document.getElementById('calcBtn').addEventListener('click',()=>{"
    "try{document.getElementById('out').textContent='= '+eval(document.getElementById('expr').value);}"
    "catch(e){document.getElementById('out').textContent='err';}});"
    "document.getElementById('addBtn').addEventListener('click',()=>{"
    "const inp=document.getElementById('todoIn'),v=inp.value.trim();if(!v)return;"
    "const li=document.createElement('li');li.textContent=v;"
    "document.getElementById('todoList').appendChild(li);inp.value='';});"
    "function paintCanvas(){"
    "const ctx=document.getElementById('cv').getContext('2d');"
    "ctx.fillStyle=mode%2===0?'#101b38':'#1b2e1e';ctx.fillRect(0,0,320,150);"
    "const cols=['#ff595e','#ffca3a','#8ac926','#1982c4','#6a4c93'];"
    "for(let i=0;i<5;i++){ctx.fillStyle=cols[(i+mode)%5];const h=25+((i*23+mode*31)%95);ctx.fillRect(24+i*56,135-h,40,h);}"
    "ctx.strokeStyle='#fff';ctx.beginPath();ctx.arc(270,42,24,0,7);ctx.stroke();"
    "ctx.fillStyle='#fff';ctx.fillText('S3811 Canvas #'+(mode+1),16,22);"
    "document.getElementById('cvInfo').textContent='Pattern '+(mode+1);}"
    "document.getElementById('drawBtn').addEventListener('click',()=>{mode++;paintCanvas();});"
    "paintCanvas();</script></body></html>";

static int b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static int fetch_data_url(const char *url, struct web_response *resp)
{
    const char *p = url + 5; /* after "data:" */
    const char *comma = p;
    while (*comma && *comma != ',')
        comma++;
    if (!*comma) {
        wf_copy(resp->why, "malformed data: URL", sizeof(resp->why));
        return 0;
    }
    int is_b64 = 0;
    char meta[128];
    int ml = (int)(comma - p);
    if (ml >= (int)sizeof(meta))
        ml = (int)sizeof(meta) - 1;
    for (int i = 0; i < ml; i++)
        meta[i] = p[i];
    meta[ml] = 0;
    if (wf_contains_ci(meta, ";base64"))
        is_b64 = 1;
    int tl = 0;
    while (meta[tl] && meta[tl] != ';' && tl < (int)sizeof(resp->content_type) - 1) {
        resp->content_type[tl] = (char)wf_lo((u8)meta[tl]);
        tl++;
    }
    resp->content_type[tl] = 0;
    if (!tl)
        wf_copy(resp->content_type, "text/plain", sizeof(resp->content_type));

    u8 *dst = wf_raw_buf();
    u32 out_len = 0;
    const char *s = comma + 1;
    if (is_b64) {
        u32 acc = 0;
        int bits = 0;
        for (; *s && out_len < WF_RAW_CAP - 1; s++) {
            int v = b64_val((u8)*s);
            if (v < 0)
                continue;
            acc = (acc << 6) | (u32)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                dst[out_len++] = (u8)((acc >> bits) & 0xFF);
            }
        }
    } else {
        for (; *s && out_len < WF_RAW_CAP - 1; s++) {
            if (*s == '%' && wf_hex((u8)s[1]) >= 0 && wf_hex((u8)s[2]) >= 0) {
                dst[out_len++] = (u8)((wf_hex((u8)s[1]) << 4) | wf_hex((u8)s[2]));
                s += 2;
            } else {
                dst[out_len++] = (u8)*s;
            }
        }
    }
    dst[out_len] = 0;
    resp->status = 200;
    resp->data = dst;
    resp->len = out_len;
    return 1;
}

static const char *guess_mime(const char *path)
{
    int n = wf_len(path);
    const char *ext = path + n;
    while (ext > path && ext[-1] != '.' && ext[-1] != '/' && ext[-1] != ':')
        ext--;
    if (wf_eq_ci(ext, "html") || wf_eq_ci(ext, "htm") || wf_eq_ci(ext, "xhtml")) return "text/html";
    if (wf_eq_ci(ext, "css"))  return "text/css";
    if (wf_eq_ci(ext, "js") || wf_eq_ci(ext, "mjs")) return "application/javascript";
    if (wf_eq_ci(ext, "json")) return "application/json";
    if (wf_eq_ci(ext, "png"))  return "image/png";
    if (wf_eq_ci(ext, "jpg") || wf_eq_ci(ext, "jpeg")) return "image/jpeg";
    if (wf_eq_ci(ext, "gif"))  return "image/gif";
    if (wf_eq_ci(ext, "bmp"))  return "image/bmp";
    if (wf_eq_ci(ext, "svg"))  return "image/svg+xml";
    return "text/plain";
}

static int fetch_about_url(const char *url, struct web_response *resp)
{
    const char *src = "<!doctype html><html><body></body></html>";
    if (wf_starts_ci(url, "about:home"))
        src = about_home_html;
    else if (wf_starts_ci(url, "about:help"))
        src = about_help_html;
    else if (wf_starts_ci(url, "about:demo"))
        src = about_demo_html;
    u8 *dst = wf_raw_buf();
    u32 n = (u32)wf_len(src);
    for (u32 i = 0; i <= n; i++)
        dst[i] = (u8)src[i];
    resp->status = 200;
    wf_copy(resp->content_type, "text/html", sizeof(resp->content_type));
    wf_copy(resp->charset, "utf-8", sizeof(resp->charset));
    resp->data = dst;
    resp->len = n;
    return 1;
}

static int fetch_file_url(const char *url, struct web_response *resp)
{
    const char *path = wf_starts_ci(url, "file:///") ? url + 8 :
                       wf_starts_ci(url, "file://")  ? url + 7 : url;
    u8 *dst = wf_raw_buf();
#ifndef WEB_HOST
    u32 total_size = 0, over = 0;
    u8 swallowed[256];
    uart_capture(swallowed, sizeof(swallowed) - 1);
    int got = disk_read_head(path, dst, WF_RAW_CAP - 1, &total_size);
    u32 sn = uart_capture_end(&over);
    swallowed[sn] = 0;
    if (got < 0) {
        wf_copy(resp->why, sn ? (const char *)swallowed : "file not found on disk", sizeof(resp->why));
        return 0;
    }
    dst[got] = 0;
    resp->len = (u32)got;
#else
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        wf_copy(resp->why, "file not found", sizeof(resp->why));
        return 0;
    }
    size_t got = fread(dst, 1, WF_RAW_CAP - 1, fp);
    fclose(fp);
    dst[got] = 0;
    resp->len = (u32)got;
#endif
    resp->status = 200;
    wf_copy(resp->content_type, guess_mime(path), sizeof(resp->content_type));
    wf_copy(resp->charset, "utf-8", sizeof(resp->charset));
    resp->data = dst;
    return 1;
}

#ifndef WEB_HOST
/* ---- Gzip & Deflate HTTP Body Decompression ---- */
static u32 wf_le16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }

/* Multi-member / lenient gzip fallback if single-member gz_unpack rejects trailing data */
static int unpack_gzip_stream(const u8 *src, u32 len, u8 *dst, u32 cap, u32 *out_len)
{
    char dummy[16];
    const char *zwhy = gz_unpack(src, len, dst, cap, out_len, dummy, sizeof(dummy));
    if (!zwhy)
        return 1;
    if (zwhy[0] == 's' && zwhy[1] == 't' && zwhy[2] == 'o' && zwhy[3] == 'p')
        return -1;
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8)
        return 0;
    u32 flags = src[3], at = 10;
    if (flags & 4) {
        if (at + 2 > len) return 0;
        at += 2 + wf_le16(src + at);
    }
    if (flags & 8) {
        while (at < len && src[at]) at++;
        at++;
    }
    if (flags & 16) {
        while (at < len && src[at]) at++;
        at++;
    }
    if (flags & 2)
        at += 2;
    if (at >= len)
        return 0;
    u32 made = 0;
    const char *why = image_inflate(src + at, len > at + 8 ? len - at - 8 : len - at, dst, cap, &made);
    if (why && why[0] == 's' && why[1] == 't' && why[2] == 'o' && why[3] == 'p')
        return -1;
    if (why && !made)
        return 0;
    *out_len = made;
    return 1;
}

static int unpack_deflate_stream(const u8 *src, u32 len, u8 *dst, u32 cap, u32 *out_len)
{
    u32 made = 0;
    /* Try RFC 1950 zlib wrapper first when CMF/FLG check passes */
    if (len >= 6 && (src[0] & 0x0F) == 8 && ((((u32)src[0] << 8) | src[1]) % 31u) == 0) {
        u32 hdr = 2u + ((src[1] & 0x20) ? 4u : 0u);
        if (len > hdr + 4) {
            const char *zwhy = image_inflate(src + hdr, len - hdr - 4, dst, cap, &made);
            if (!zwhy) {
                *out_len = made;
                return 1;
            }
            if (zwhy[0] == 's' && zwhy[1] == 't' && zwhy[2] == 'o' && zwhy[3] == 'p')
                return -1;
        }
    }
    /* Raw RFC 1951 deflate fallback */
    const char *why = image_inflate(src, len, dst, cap, &made);
    if (!why) {
        *out_len = made;
        return 1;
    }
    if (why[0] == 's' && why[1] == 't' && why[2] == 'o' && why[3] == 'p')
        return -1;
    return 0;
}

/* ---- HTTP/1.1 Response Header & Framing Parser ---- */
enum {
    PH_HEADER = 0,
    PH_FIXED,
    PH_CHUNK_SIZE,
    PH_CHUNK_EXT,
    PH_CHUNK_DATA,
    PH_CHUNK_CRLF,
    PH_CHUNK_TRAILER,
    PH_UNTIL_CLOSE,
    PH_DONE,
    PH_ERROR
};

struct http_parser {
    int  phase;
    u32  head_len;
    int  nl_seq;
    int  status;
    int  has_cl;
    u32  cl_rem;
    int  chunked;
    int  conn_close;
    u32  chunk_rem;
    int  chunk_digits;
    int  trailer_cols;
    int  stop_on_cap;
    char encoding[32];
    char content_type[WEB_TYPE_MAX];
    char charset[WEB_CHARSET_MAX];
    char location[WEB_URL_MAX];
    u8  *body;
    u32  body_len;
    u32  body_cap;
    const char *req_url;
};

static void parse_content_type_line(const char *val, char *mime, int mime_cap, char *charset, int cs_cap)
{
    while (*val == ' ' || *val == '\t')
        val++;
    int k = 0;
    while (*val && *val != ';' && *val != ' ' && *val != '\r' && *val != '\n' && k < mime_cap - 1)
        mime[k++] = (char)wf_lo((u8)*val++);
    mime[k] = 0;
    while (*val) {
        if (wf_starts_ci(val, "charset=")) {
            val += 8;
            if (*val == '"' || *val == '\'')
                val++;
            int c = 0;
            while (*val && *val != '"' && *val != '\'' && *val != ';' && *val != ' ' &&
                   *val != '\r' && *val != '\n' && c < cs_cap - 1)
                charset[c++] = (char)wf_lo((u8)*val++);
            charset[c] = 0;
            return;
        }
        val++;
    }
}

static void on_headers_complete(struct wf_work *w, struct http_parser *hp)
{
    w->head[hp->head_len] = 0;
    const char *p = w->head;
    while (*p && *p != ' ' && *p != '\n')
        p++;
    while (*p == ' ')
        p++;
    hp->status = 0;
    if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' && p[2] >= '0' && p[2] <= '9')
        hp->status = (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');

    /* HTTP/1.0 defaults to close unless Connection: keep-alive */
    hp->conn_close = wf_starts_ci(w->head, "HTTP/1.0");
    hp->has_cl = 0;
    hp->cl_rem = 0;
    hp->chunked = 0;
    hp->encoding[0] = 0;
    hp->location[0] = 0;

    const char *line = w->head;
    while (*line) {
        const char *next = line;
        while (*next && *next != '\n')
            next++;
        if (*next == '\n')
            next++;
        if (wf_starts_ci(line, "content-length:")) {
            const char *v = line + 15;
            while (*v == ' ' || *v == '\t') v++;
            u32 n = 0;
            int d = 0;
            while (*v >= '0' && *v <= '9') {
                n = n * 10u + (u32)(*v++ - '0');
                d++;
            }
            if (d > 0) {
                hp->has_cl = 1;
                hp->cl_rem = n;
            }
        } else if (wf_starts_ci(line, "transfer-encoding:")) {
            const char *v = line + 18;
            char tmp[64];
            int k = 0;
            while (*v && *v != '\r' && *v != '\n' && k < (int)sizeof(tmp) - 1)
                tmp[k++] = *v++;
            tmp[k] = 0;
            if (wf_contains_ci(tmp, "chunked"))
                hp->chunked = 1;
        } else if (wf_starts_ci(line, "content-encoding:")) {
            const char *v = line + 17;
            while (*v == ' ' || *v == '\t') v++;
            int k = 0;
            while (*v && *v != '\r' && *v != '\n' && k < (int)sizeof(hp->encoding) - 1)
                hp->encoding[k++] = (char)wf_lo((u8)*v++);
            hp->encoding[k] = 0;
        } else if (wf_starts_ci(line, "content-type:")) {
            parse_content_type_line(line + 13, hp->content_type, sizeof(hp->content_type),
                                    hp->charset, sizeof(hp->charset));
        } else if (wf_starts_ci(line, "location:")) {
            const char *v = line + 9;
            while (*v == ' ' || *v == '\t') v++;
            int k = 0;
            while (*v && *v != '\r' && *v != '\n' && k < (int)sizeof(hp->location) - 1)
                hp->location[k++] = *v++;
            hp->location[k] = 0;
        } else if (wf_starts_ci(line, "connection:")) {
            const char *v = line + 11;
            char tmp[48];
            int k = 0;
            while (*v && *v != '\r' && *v != '\n' && k < (int)sizeof(tmp) - 1)
                tmp[k++] = *v++;
            tmp[k] = 0;
            if (wf_contains_ci(tmp, "close"))
                hp->conn_close = 1;
            else if (wf_contains_ci(tmp, "keep-alive"))
                hp->conn_close = 0;
        } else if (wf_starts_ci(line, "set-cookie:")) {
            web_cookie_set(hp->req_url, line + 11);
        }
        line = next;
    }

    if (hp->status >= 100 && hp->status < 200 && hp->status != 101) {
        hp->head_len = 0;
        hp->nl_seq = 0;
        hp->phase = PH_HEADER;
        return;
    }
    if (hp->status == 204 || hp->status == 304) {
        hp->phase = PH_DONE;
    } else if (hp->chunked) {
        hp->chunk_rem = 0;
        hp->chunk_digits = 0;
        hp->phase = PH_CHUNK_SIZE;
    } else if (hp->has_cl) {
        hp->phase = hp->cl_rem == 0 ? PH_DONE : PH_FIXED;
    } else {
        hp->conn_close = 1;
        hp->phase = PH_UNTIL_CLOSE;
    }
}

static void wf_copy_bytes(u8 * restrict dst, const u8 * restrict src, u32 n)
{
    if ((((unsigned long)dst | (unsigned long)src) & 3u) == 0) {
        u32 * restrict dw = (u32 * restrict)dst;
        const u32 * restrict sw = (const u32 * restrict)src;
        u32 nw = n >> 2;
        for (u32 k = 0; k < nw; k++)
            dw[k] = sw[k];
        dst += nw << 2;
        src += nw << 2;
        n &= 3u;
    }
    for (u32 k = 0; k < n; k++)
        dst[k] = src[k];
}

/* Feed `len` bytes into HTTP parser; returns bytes consumed before PH_DONE */
static u32 http_parser_feed(struct wf_work *w, struct http_parser *hp, const u8 *buf, u32 len)
{
    u32 i = 0;
    while (i < len && hp->phase != PH_DONE && hp->phase != PH_ERROR) {
        u8 b = buf[i];
        switch (hp->phase) {
        case PH_HEADER:
            i++;
            if (hp->head_len < WF_HEAD_MAX - 1)
                w->head[hp->head_len++] = (char)b;
            if (b == '\n') {
                if (++hp->nl_seq == 2)
                    on_headers_complete(w, hp);
            } else if (b != '\r') {
                hp->nl_seq = 0;
            }
            break;

        case PH_FIXED: {
            u32 take = len - i;
            if (take > hp->cl_rem)
                take = hp->cl_rem;
            u32 copy_n = hp->body_len + take <= hp->body_cap ? take :
                         (hp->body_cap > hp->body_len ? hp->body_cap - hp->body_len : 0);
            if (copy_n)
                wf_copy_bytes(hp->body + hp->body_len, buf + i, copy_n);
            hp->body_len += copy_n;
            hp->cl_rem -= take;
            i += take;
            if (hp->cl_rem == 0)
                hp->phase = PH_DONE;
            else if (hp->stop_on_cap && hp->body_len >= hp->body_cap) {
                hp->conn_close = 1;
                hp->phase = PH_DONE;
            }
            break;
        }

        case PH_UNTIL_CLOSE: {
            u32 take = len - i;
            u32 copy_n = hp->body_len + take <= hp->body_cap ? take :
                         (hp->body_cap > hp->body_len ? hp->body_cap - hp->body_len : 0);
            if (copy_n)
                wf_copy_bytes(hp->body + hp->body_len, buf + i, copy_n);
            hp->body_len += copy_n;
            i += take;
            if (hp->stop_on_cap && hp->body_len >= hp->body_cap) {
                hp->conn_close = 1;
                hp->phase = PH_DONE;
            }
            break;
        }

        case PH_CHUNK_SIZE: {
            i++;
            if (b == '\r')
                break;
            if (b == ' ' || b == '\t')
                break;
            if (b == ';') {
                hp->phase = PH_CHUNK_EXT;
                break;
            }
            if (b == '\n') {
                if (!hp->chunk_digits)
                    break; /* tolerate extra blank line before size */
                if (hp->chunk_rem == 0) {
                    hp->trailer_cols = 0;
                    hp->phase = PH_CHUNK_TRAILER;
                } else {
                    hp->phase = PH_CHUNK_DATA;
                }
                break;
            }
            int hv = wf_hex(b);
            if (hv < 0) {
                hp->phase = PH_ERROR;
                break;
            }
            hp->chunk_rem = (hp->chunk_rem << 4) | (u32)hv;
            hp->chunk_digits++;
            break;
        }

        case PH_CHUNK_EXT:
            i++;
            if (b == '\n') {
                if (hp->chunk_rem == 0) {
                    hp->trailer_cols = 0;
                    hp->phase = PH_CHUNK_TRAILER;
                } else {
                    hp->phase = PH_CHUNK_DATA;
                }
            }
            break;

        case PH_CHUNK_DATA: {
            u32 take = len - i;
            if (take > hp->chunk_rem)
                take = hp->chunk_rem;
            u32 copy_n = hp->body_len + take <= hp->body_cap ? take :
                         (hp->body_cap > hp->body_len ? hp->body_cap - hp->body_len : 0);
            if (copy_n)
                wf_copy_bytes(hp->body + hp->body_len, buf + i, copy_n);
            hp->body_len += copy_n;
            hp->chunk_rem -= take;
            i += take;
            if (hp->chunk_rem == 0)
                hp->phase = PH_CHUNK_CRLF;
            else if (hp->stop_on_cap && hp->body_len >= hp->body_cap) {
                hp->conn_close = 1;
                hp->phase = PH_DONE;
            }
            break;
        }

        case PH_CHUNK_CRLF:
            i++;
            if (b == '\n') {
                hp->chunk_rem = 0;
                hp->chunk_digits = 0;
                hp->phase = PH_CHUNK_SIZE;
            }
            break;

        case PH_CHUNK_TRAILER:
            i++;
            if (b == '\r')
                break;
            if (b == '\n') {
                if (hp->trailer_cols == 0)
                    hp->phase = PH_DONE;
                hp->trailer_cols = 0;
            } else {
                hp->trailer_cols++;
            }
            break;
        }
    }
    return i;
}

static int wait_tcp_open(struct wf_work *w, int c, char *why, int why_cap)
{
    u64 t0 = now_ms();
    for (;;) {
        int st = tcp_status(c);
        if (st == TCP_OPEN)
            return 1;
        if (st != TCP_CONNECTING) {
            wf_copy(why, tcp_why(c), why_cap);
            return 0;
        }
        if (now_ms() - t0 > WF_CONN_MS) {
            wf_copy(why, "connection timed out (10 s)", why_cap);
            return 0;
        }
        if (w->poll_fn ? w->poll_fn() : (uart_getc() == 3)) {
            wf_copy(why, "stopped", why_cap);
            return 0;
        }
        if (!w->poll_fn)
            eth_service();
    }
}

static int tcp_write_all(struct wf_work *w, int c, const void *data, int len, char *why, int why_cap)
{
    const u8 *p = (const u8 *)data;
    int sent = 0;
    u64 since = now_ms();
    while (sent < len) {
        int n = tcp_send(c, p + sent, len - sent);
        if (n > 0) {
            sent += n;
            tcp_push(c);
            since = now_ms();
            continue;
        }
        int st = tcp_status(c);
        if (st != TCP_OPEN) {
            wf_copy(why, st == TCP_FAILED ? tcp_why(c) : "connection closed by server", why_cap);
            return 0;
        }
        if (now_ms() - since > WF_IDLE_MS) {
            wf_copy(why, "send timed out", why_cap);
            return 0;
        }
        if (w->poll_fn ? w->poll_fn() : (uart_getc() == 3)) {
            wf_copy(why, "stopped", why_cap);
            return 0;
        }
        if (!w->poll_fn)
            eth_service();
    }
    return 1;
}

/* Did BearSSL reject handshake due to protocol version / cipher / X.509 sig algorithm? */
static int tls_needs_gateway(int err)
{
    if (err == 70 + 256 || err == 40 + 256) /* fatal alert 70 protocol_version, 40 handshake_failure */
        return 1;
    /* BR_ERR_BAD_VERSION=5, BR_ERR_UNSUPPORTED_VERSION=7, BR_ERR_BAD_CIPHER_SUITE=14,
       BR_ERR_X509_UNSUPPORTED=35, BR_ERR_X509_LIMIT_EXCEEDED=36 */
    if (err == 5 || err == 7 || err == 14 || err == 35 || err == 36)
        return 1;
    return 0;
}

/* Single HTTP/1.1 transaction (no redirect loop yet). Returns:
   1 = got response, 0 = failed, -2 = TLS rejected & auto-gateway can retry */
static int fetch_http_once(struct wf_work *w, const struct web_request *req,
                           const char *url, int via_proxy, struct web_response *resp)
{
    int is_tls = 0;
    u16 port = 80;
    char host[96], target[WEB_URL_MAX];
    char connect_host[96];
    u16 connect_port = 80;

    if (via_proxy) {
        is_tls = 0;
        wf_copy(connect_host, w->proxy_host, sizeof(connect_host));
        connect_port = w->proxy_port;
        /* Gateway accepts GET /https://example.com/path HTTP/1.1 */
        int at = wf_append(target, 0, sizeof(target), "/");
        wf_append(target, at, sizeof(target), url);
        wf_copy(host, w->proxy_host, sizeof(host));
        port = w->proxy_port;
    } else {
        if (!parse_http_url(url, &is_tls, host, sizeof(host), &port, target, sizeof(target))) {
            wf_copy(resp->why, "invalid HTTP/HTTPS URL", sizeof(resp->why));
            return 0;
        }
        wf_copy(connect_host, host, sizeof(connect_host));
        connect_port = port;
    }

    int method_post = req->method && wf_eq_ci(req->method, "POST");
    int tried_reuse = 0;

retry_fresh:
    ;
    int c = -1;
    int reused = 0;
    if (!tried_reuse && w->ka_conn >= 0 && w->ka_tls == is_tls &&
        w->ka_check == (req->check_cert ? 1 : 0) && w->ka_port == connect_port &&
        wf_eq_ci(w->ka_host, connect_host) && tcp_status(w->ka_conn) == TCP_OPEN &&
        tcp_unread(w->ka_conn) == 0 && (!is_tls || tls_available() == 0)) {
        c = w->ka_conn;
        reused = 1;
    } else {
        web_fetch_close_idle();
        u8 ip[4];
        if (!eth_parse_ip(connect_host, ip)) {
            if (!eth_ready()) {
                wf_copy(resp->why, "Ethernet has no DHCP address", sizeof(resp->why));
                return 0;
            }
            int dns_cached = 0;
            u32 now_sec = uptime_s();
            for (int di = 0; di < WF_DNS_CACHE; di++) {
                if (w->dns[di].used && (now_sec - w->dns[di].stamp_s) < 300u &&
                    wf_eq_ci(w->dns[di].host, connect_host)) {
                    ip[0] = w->dns[di].ip[0]; ip[1] = w->dns[di].ip[1];
                    ip[2] = w->dns[di].ip[2]; ip[3] = w->dns[di].ip[3];
                    dns_cached = 1;
                    break;
                }
            }
            if (!dns_cached) {
                if (w->poll_fn) {
                    int ok_dns = 0;
                    for (int attempt = 0; attempt < 3 && !ok_dns; attempt++) {
                        if (eth_dns_start(connect_host) < 0)
                            break;
                        u64 dt = now_ms();
                        while (now_ms() - dt < 1500) {
                            int dr = eth_dns_result(ip);
                            if (dr == 1) { ok_dns = 1; break; }
                            if (dr < 0)  { wf_copy(resp->why, "domain name not found (DNS)", sizeof(resp->why)); return 0; }
                            if (w->poll_fn()) { wf_copy(resp->why, "stopped", sizeof(resp->why)); return 0; }
                        }
                    }
                    if (!ok_dns) {
                        wf_copy(resp->why, "DNS lookup timed out", sizeof(resp->why));
                        return 0;
                    }
                } else {
                    u32 over = 0;
                    u8 dns_msg[160];
                    uart_capture(dns_msg, sizeof(dns_msg) - 1);
                    int ok_dns = eth_lookup(connect_host, ip, "browser");
                    u32 dn = uart_capture_end(&over);
                    dns_msg[dn] = 0;
                    if (!ok_dns) {
                        for (u32 i = 0; i < dn; i++)
                            if (dns_msg[i] == '\r' || dns_msg[i] == '\n') { dns_msg[i] = 0; break; }
                        wf_copy(resp->why, dn ? (const char *)dns_msg : "DNS lookup failed", sizeof(resp->why));
                        return 0;
                    }
                }
                int dslot = -1;
                for (int di = 0; di < WF_DNS_CACHE; di++) {
                    if (!w->dns[di].used) { dslot = di; break; }
                }
                if (dslot < 0) dslot = (int)(w->dns_seq++ % WF_DNS_CACHE);
                w->dns[dslot].used = 1;
                w->dns[dslot].ip[0] = ip[0]; w->dns[dslot].ip[1] = ip[1];
                w->dns[dslot].ip[2] = ip[2]; w->dns[dslot].ip[3] = ip[3];
                w->dns[dslot].stamp_s = now_sec;
                wf_copy(w->dns[dslot].host, connect_host, sizeof(w->dns[dslot].host));
            }
        }
        c = tcp_connect(ip, connect_port);
        if (c < 0) {
            wf_copy(resp->why, eth_ready() ? "no network route (ARP)" : "Ethernet has no DHCP address",
                    sizeof(resp->why));
            return 0;
        }
        if (!wait_tcp_open(w, c, resp->why, sizeof(resp->why))) {
            tcp_abort(c);
            return 0;
        }
        if (is_tls) {
            if (!tls_begin_quiet(c, connect_host, req->check_cert, 1)) {
                int terr = tls_last_error();
                wf_copy(resp->why, tls_why(), sizeof(resp->why));
                tcp_abort(c);
                if (!via_proxy && w->proxy_mode == WEB_PROXY_AUTO && w->proxy_host[0] && tls_needs_gateway(terr))
                    return -2;
                return 0;
            }
            wf_copy(w->ka_tls_info, tls_info(), sizeof(w->ka_tls_info));
        } else {
            w->ka_tls_info[0] = 0;
        }
        w->ka_conn = c;
        w->ka_tls = is_tls;
        w->ka_check = req->check_cert ? 1 : 0;
        w->ka_port = connect_port;
        wf_copy(w->ka_host, connect_host, sizeof(w->ka_host));
    }

    /* Build HTTP/1.1 request headers */
    int at = 0;
    at = wf_append(w->req, at, WF_REQ_MAX, method_post ? "POST " : "GET ");
    at = wf_append(w->req, at, WF_REQ_MAX, target);
    at = wf_append(w->req, at, WF_REQ_MAX, " HTTP/1.1\r\nHost: ");
    at = wf_append(w->req, at, WF_REQ_MAX, host);
    if ((is_tls && port != 443) || (!is_tls && port != 80)) {
        at = wf_append(w->req, at, WF_REQ_MAX, ":");
        at = wf_append_u32(w->req, at, WF_REQ_MAX, port);
    }
    at = wf_append(w->req, at, WF_REQ_MAX, "\r\nUser-Agent: ");
    at = wf_append(w->req, at, WF_REQ_MAX,
                   !via_proxy && is_video_site_host(host) ? WEB_CLIENT_AGENT : WEB_USER_AGENT);
    at = wf_append(w->req, at, WF_REQ_MAX, "\r\nAccept: ");
    at = wf_append(w->req, at, WF_REQ_MAX,
                   req->accept ? req->accept :
                   "text/html,application/xhtml+xml,application/xml;q=0.9,image/*,*/*;q=0.8");
    at = wf_append(w->req, at, WF_REQ_MAX,
                   "\r\nAccept-Language: pl,en-US;q=0.9,en;q=0.8\r\nAccept-Encoding: gzip, deflate\r\n"
                   "Connection: keep-alive\r\n");
    if (req->referer && req->referer[0]) {
        at = wf_append(w->req, at, WF_REQ_MAX, "Referer: ");
        at = wf_append(w->req, at, WF_REQ_MAX, req->referer);
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\n");
    }
    char *cookie_buf = w->cookie_hdr;
    if (web_cookie_header(url, cookie_buf, sizeof(w->cookie_hdr)) > 0) {
        at = wf_append(w->req, at, WF_REQ_MAX, "Cookie: ");
        at = wf_append(w->req, at, WF_REQ_MAX, cookie_buf);
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\n");
    }
    /* Fetch metadata, as Firefox sends it: some sites' bot filters (elektroda.pl's
       Akamai) never answer a request without it -- the connection just stays silent */
    if (!req->dest || !req->dest[0] || wf_eq_ci(req->dest, "document")) {
        at = wf_append(w->req, at, WF_REQ_MAX, "Upgrade-Insecure-Requests: 1\r\n"
                       "Sec-Fetch-Dest: document\r\nSec-Fetch-Mode: navigate\r\nSec-Fetch-Site: ");
        at = wf_append(w->req, at, WF_REQ_MAX, wf_fetch_site(req->referer, host));
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\nSec-Fetch-User: ?1\r\n");
    } else {
        at = wf_append(w->req, at, WF_REQ_MAX, "Sec-Fetch-Dest: ");
        at = wf_append(w->req, at, WF_REQ_MAX, req->dest);
        at = wf_append(w->req, at, WF_REQ_MAX, wf_eq_ci(req->dest, "empty") ? "\r\nSec-Fetch-Mode: cors"
                                                                          : "\r\nSec-Fetch-Mode: no-cors");
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\nSec-Fetch-Site: ");
        at = wf_append(w->req, at, WF_REQ_MAX, wf_fetch_site(req->referer, host));
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\n");
    }
    if (method_post) {
        at = wf_append(w->req, at, WF_REQ_MAX, "Content-Type: ");
        at = wf_append(w->req, at, WF_REQ_MAX,
                       req->content_type ? req->content_type : "application/x-www-form-urlencoded");
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\nContent-Length: ");
        at = wf_append_u32(w->req, at, WF_REQ_MAX, req->body_len);
        at = wf_append(w->req, at, WF_REQ_MAX, "\r\n");
    }
    at = wf_append(w->req, at, WF_REQ_MAX, "\r\n");

    int send_ok = 1;
    if (is_tls) {
        if (tls_write(w->req, at) < 0)
            send_ok = 0;
        if (send_ok && method_post && req->body && req->body_len > 0) {
            if (tls_write(req->body, (int)req->body_len) < 0)
                send_ok = 0;
        }
        if (!send_ok)
            wf_copy(resp->why, tls_why(), sizeof(resp->why));
    } else {
        if (!tcp_write_all(w, c, w->req, at, resp->why, sizeof(resp->why)))
            send_ok = 0;
        if (send_ok && method_post && req->body && req->body_len > 0) {
            if (!tcp_write_all(w, c, req->body, (int)req->body_len, resp->why, sizeof(resp->why)))
                send_ok = 0;
        }
    }
    if (!send_ok) {
        w->ka_conn = -1;
        if (is_tls) tls_end();
        tcp_abort(c);
        if (reused && !tried_reuse) {
            tried_reuse = 1;
            resp->why[0] = 0;
            goto retry_fresh;
        }
        return 0;
    }

    struct http_parser hp;
    u8 *hp_z = (u8 *)&hp;
    for (u32 i = 0; i < sizeof(hp); i++)
        hp_z[i] = 0;
    hp.body = wf_raw_buf();
    hp.body_cap = (req->max_bytes && req->max_bytes < WF_RAW_CAP - 1) ? req->max_bytes : WF_RAW_CAP - 1;
    hp.stop_on_cap = (req->max_bytes > 0 && req->max_bytes < WF_RAW_CAP - 1) ? 1 : 0;
    hp.req_url = url;

    u32 idle_ms = (!req->dest || !req->dest[0] || wf_eq_ci(req->dest, "document")) ? WF_DOC_IDLE_MS : WF_IDLE_MS;
#ifndef WEB_HOST
    if (is_tls)
        tls_set_idle(idle_ms);
#endif
    u64 last_io = now_ms();
    int peer_eof = 0;
    while (hp.phase != PH_DONE && hp.phase != PH_ERROR) {
        int k = 0;
        if (is_tls) {
            k = tls_read(w->io, sizeof(w->io));
            if (k == 0) {
                peer_eof = 1;
                break;
            }
            if (k < 0) {
                wf_copy(resp->why, tls_why(), sizeof(resp->why));
                break;
            }
        } else {
            k = tcp_recv(c, w->io, sizeof(w->io));
            if (k <= 0) {
                int st = tcp_status(c);
                if (st == TCP_FAILED) {
                    wf_copy(resp->why, tcp_why(c), sizeof(resp->why));
                    break;
                }
                if (st != TCP_OPEN) {
                    peer_eof = 1;
                    break;
                }
                if (now_ms() - last_io > idle_ms) {
                    wf_copy(resp->why, idle_ms == WF_DOC_IDLE_MS ? "server sent no data for 20 s"
                                                                 : "server sent no data for 8 s", sizeof(resp->why));
                    break;
                }
                if (w->poll_fn ? w->poll_fn() : (uart_getc() == 3)) {
                    wf_copy(resp->why, "stopped", sizeof(resp->why));
                    break;
                }
                if (!w->poll_fn)
                    eth_service();
                continue;
            }
            if (w->poll_fn && w->poll_fn()) {
                wf_copy(resp->why, "stopped", sizeof(resp->why));
                hp.conn_close = 1;
                break;
            }
        }
        last_io = now_ms();
        u32 used = http_parser_feed(w, &hp, w->io, (u32)k);
        if (hp.phase == PH_DONE && used < (u32)k) {
            /* Unexpected trailing bytes after framed message: don't reuse socket */
            hp.conn_close = 1;
        }
    }

    /* If reused Keep-Alive connection closed immediately with 0 bytes before headers, reconnect cleanly! */
    if (reused && !tried_reuse && hp.head_len == 0 && hp.body_len == 0) {
        w->ka_conn = -1;
        if (is_tls) tls_end();
        tcp_abort(c);
        tried_reuse = 1;
        resp->why[0] = 0;
        goto retry_fresh;
    }

    if (hp.phase == PH_UNTIL_CLOSE && peer_eof)
        hp.phase = PH_DONE;

    /* Close socket if server requested close, EOF happened, or error occurred */
    if (hp.conn_close || peer_eof || hp.phase != PH_DONE) {
        w->ka_conn = -1;
        if (is_tls)
            tls_end();
        if (hp.phase == PH_DONE)
            tcp_close(c);
        else
            tcp_abort(c);
    }

    if (!hp.status && hp.head_len == 0) {
        if (!resp->why[0])
            wf_copy(resp->why, "empty response from server", sizeof(resp->why));
        return 0;
    }
    if (hp.phase == PH_ERROR) {
        wf_copy(resp->why, "malformed chunked HTTP response", sizeof(resp->why));
        return 0;
    }

    resp->status = hp.status;
    resp->used_tls = is_tls || (via_proxy && wf_starts_ci(url, "https://"));
    resp->cert_checked = is_tls ? (req->check_cert ? 1 : 0) : (via_proxy ? 1 : 0);
    resp->used_proxy = via_proxy;
    resp->reused_conn = reused;
    wf_copy(resp->content_type, hp.content_type[0] ? hp.content_type : "text/html", sizeof(resp->content_type));
    wf_copy(resp->charset, hp.charset, sizeof(resp->charset));
    wf_copy(resp->tls_summary, via_proxy ? "HTTPS via Gateway" : w->ka_tls_info, sizeof(resp->tls_summary));
    wf_copy(w->loc, hp.location, sizeof(w->loc));

    /* Decompress gzip / deflate if needed */
    hp.body[hp.body_len] = 0;
    resp->data = hp.body;
    resp->len = hp.body_len;
    if (hp.body_len > 0 && (wf_contains_ci(hp.encoding, "gzip") || gz_is(hp.body, hp.body_len))) {
        u8 *dec = wf_dec_buf();
        u32 dec_len = 0;
        int (*prev_ip)(void) = image_poll;
        if (!image_poll && w->decode_poll_fn)
            image_poll = w->decode_poll_fn;
        int gr = unpack_gzip_stream(hp.body, hp.body_len, dec, WF_DEC_CAP - 1, &dec_len);
        image_poll = prev_ip;
        if (gr > 0) {
            dec[dec_len] = 0;
            resp->data = dec;
            resp->len = dec_len;
        } else {
            wf_copy(resp->why, gr < 0 ? "stopped" : "gzip decompression failed", sizeof(resp->why));
            return 0;
        }
    } else if (hp.body_len > 0 && wf_contains_ci(hp.encoding, "deflate")) {
        u8 *dec = wf_dec_buf();
        u32 dec_len = 0;
        int (*prev_ip)(void) = image_poll;
        if (!image_poll && w->decode_poll_fn)
            image_poll = w->decode_poll_fn;
        int dr = unpack_deflate_stream(hp.body, hp.body_len, dec, WF_DEC_CAP - 1, &dec_len);
        image_poll = prev_ip;
        if (dr > 0) {
            dec[dec_len] = 0;
            resp->data = dec;
            resp->len = dec_len;
        } else {
            wf_copy(resp->why, dr < 0 ? "stopped" : "deflate decompression failed", sizeof(resp->why));
            return 0;
        }
    }
    resp->why[0] = 0;
    return 1;
}
#endif

int web_fetch(const struct web_request *req, struct web_response *resp)
{
    struct wf_work *w = wf_state();
    u8 *rz = (u8 *)resp;
    for (u32 i = 0; i < sizeof(*resp); i++)
        rz[i] = 0;

    if (!req || !req->url || !req->url[0]) {
        wf_copy(resp->why, "empty URL", sizeof(resp->why));
        return 0;
    }

#ifndef WEB_HOST
    u64 t0 = now_ms();
#endif
    web_url_from_input(req->url, w->cur_url, sizeof(w->cur_url));
    wf_copy(resp->final_url, w->cur_url, sizeof(resp->final_url));

    if (wf_starts_ci(w->cur_url, "about:"))
        return fetch_about_url(w->cur_url, resp);
    if (wf_starts_ci(w->cur_url, "data:"))
        return fetch_data_url(w->cur_url, resp);
    if (wf_starts_ci(w->cur_url, "file://") || is_disk_path(w->cur_url))
        return fetch_file_url(w->cur_url, resp);

#ifdef WEB_HOST
    wf_copy(resp->why, "network fetch disabled in host unit build", sizeof(resp->why));
    return 0;
#else
    /* the session cache: an answer kept from an earlier page */
    u32 ch1 = 0, ch2 = 0, cn = 0;
    int cacheable = w->cache_mem && wf_cacheable(req, w->cur_url);
    if (cacheable) {
        wf_url_hashes(w->cur_url, &ch1, &ch2, &cn);
        struct wf_cache_entry *e = wf_cache_find(w, ch1, ch2, cn);
        if (e && (e->off > w->cache_size || e->len > w->cache_size - e->off ||
                  wf_fnv(w->cache_mem + e->off, e->len) != e->sum)) {
            e->valid = 0;               /* (written over since: a game player's pictures) */
            e = 0;
        }
        if (e && (!req->max_bytes || e->len <= req->max_bytes)) {
            u8 *buf = wf_raw_buf();     /* (a copy: callers may change what they are given) */
            wf_copy_bytes(buf, w->cache_mem + e->off, e->len);
            buf[e->len] = 0;
            resp->status = 200;
            resp->data = buf;
            resp->len = e->len;
            resp->used_tls = e->tls;
            resp->cert_checked = e->checked;
            resp->from_cache = 1;
            wf_copy(resp->content_type, e->type, sizeof(resp->content_type));
            wf_copy(resp->charset, e->charset, sizeof(resp->charset));
            e->stamp = now_ms();        /* (used: kept the longest) */
            w->cache_hits++;
            return 1;
        }
    }
    struct web_request cur_req = *req;
    for (int hop = 0; hop < WF_REDIRECTS; hop++) {
        wf_copy(resp->final_url, w->cur_url, sizeof(resp->final_url));
        int via_proxy = (w->proxy_mode == WEB_PROXY_ALWAYS && w->proxy_host[0] != 0);
        int r = fetch_http_once(w, &cur_req, w->cur_url, via_proxy, resp);
        if (r == -2) {
            resp->why[0] = 0;
            r = fetch_http_once(w, &cur_req, w->cur_url, 1, resp);
        }
        if (!r) {
            resp->elapsed_ms = (u32)(now_ms() - t0);
            return 0;
        }
        int sc = resp->status;
        if ((sc == 301 || sc == 302 || sc == 303 || sc == 307 || sc == 308) && w->loc[0]) {
            char next_url[WEB_URL_MAX];
            if (!web_url_resolve(w->cur_url, w->loc, next_url, sizeof(next_url))) {
                wf_copy(resp->why, "redirect URL too long", sizeof(resp->why));
                return 0;
            }
            wf_copy(w->cur_url, next_url, sizeof(w->cur_url));
            if (sc == 301 || sc == 302 || sc == 303) {
                cur_req.method = "GET";
                cur_req.body = 0;
                cur_req.body_len = 0;
            }
            if (wf_starts_ci(w->cur_url, "about:"))
                return fetch_about_url(w->cur_url, resp);
            if (wf_starts_ci(w->cur_url, "data:"))
                return fetch_data_url(w->cur_url, resp);
            continue;
        }
        resp->elapsed_ms = (u32)(now_ms() - t0);
        if (cacheable)
            wf_cache_store(w, ch1, ch2, cn, resp);
        return 1;
    }
    wf_copy(resp->why, "too many HTTP redirects", sizeof(resp->why));
    return 0;
#endif
}
