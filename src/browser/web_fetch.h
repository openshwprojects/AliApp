/* web_fetch.h: HTTP/1.1, HTTPS (BearSSL TLS 1.2 + session resumption + ALPN,
   with optional TLS-1.3 gateway fallback), chunked transfer decoding,
   gzip/deflate decompression, cookies, local disk files, and data:/about: URLs.
   Zero static .bss: state and 8 MB receive/decompress buffers live at WGET_PHYS. */
#ifndef DEMO_WEB_FETCH_H
#define DEMO_WEB_FETCH_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed int s32;

/* What the browser says it is: in every request's User-Agent header and in
   JavaScript's navigator.userAgent -- desktop Firefox (140 ESR, on Linux), so
   that sites send the pages they send Firefox, not a fallback for an unknown
   browser */
#define WEB_USER_AGENT   "Mozilla/5.0 (X11; Linux x86_64; rv:140.0) Gecko/20100101 Firefox/140.0"

/* YouTube: its pages and its player are a JavaScript application this browser cannot run, so youtube.com and
   youtu.be links go to an Invidious server instead -- YouTube's videos as plain HTML pages, each video's <video>
   with an MP4 (H.264) the box's own player plays ('play', through netstream.c).  To that server (and its
   subdomains: its video proxy) the browser says what it is, not Firefox: such servers stop browsers with a
   proof-of-work page (Anubis) that needs a JavaScript engine this one is not, and let other clients through. */
#define WEB_VIDEO_SITE_DEFAULT "invidious.tiekoetter.com"
#define WEB_CLIENT_AGENT       "AliApp/4 (ALi set-top box browser)"

#define WEB_URL_MAX      1024
#define WEB_TYPE_MAX     96
#define WEB_CHARSET_MAX  32
#define WEB_WHY_MAX      128

enum {
    WEB_PROXY_OFF    = 0,   /* Direct BearSSL TLS 1.2 on the box */
    WEB_PROXY_AUTO   = 1,   /* Direct TLS 1.2 first; gateway fallback on TLS 1.3 / cert-alg rejection */
    WEB_PROXY_ALWAYS = 2    /* Route all HTTP/HTTPS requests through the gateway */
};

struct web_request {
    const char *url;
    const char *method;         /* "GET" (0 defaults to GET) or "POST" */
    const char *referer;        /* optional Referer URL */
    const char *accept;         /* optional Accept header override */
    const char *dest;           /* Sec-Fetch-Dest: 0 = "document" (a page: navigation headers), or "style",
                                   "script", "image" (no-cors) or "empty" (fetch() / XHR: cors) */
    const char *content_type;   /* for POST: e.g. "application/x-www-form-urlencoded" */
    const u8   *body;           /* optional POST payload */
    u32         body_len;
    u32         max_bytes;      /* 0 -> default (4 MB) */
    int         check_cert;     /* 1: verify X.509 against Mozilla roots + NTP clock; 0: skip check */
};

struct web_response {
    int   status;                       /* HTTP status (200, 404, ...) or 200 for local/data/about */
    int   used_tls;                     /* 1: fetched over HTTPS */
    int   cert_checked;                 /* 1: X.509 chain verified */
    int   used_proxy;                   /* 1: fetched via HTTPS gateway */
    int   reused_conn;                  /* 1: reused HTTP/1.1 Keep-Alive connection */
    int   from_cache;                   /* 1: from the session cache (web_fetch_set_cache), no request made */
    u32   elapsed_ms;
    char  final_url[WEB_URL_MAX];       /* URL after redirects */
    char  content_type[WEB_TYPE_MAX];   /* lowercase MIME type, e.g. "text/html" */
    char  charset[WEB_CHARSET_MAX];     /* lowercase charset if given, e.g. "utf-8", "iso-8859-2" */
    char  tls_summary[80];              /* e.g. "TLS 1.2, ECDHE_ECDSA_WITH_CHACHA20_POLY1305" */
    char  why[WEB_WHY_MAX];             /* "" on success, human-readable error on failure */
    u8   *data;                         /* NUL-terminated response bytes in high RAM (valid until next fetch) */
    u32   len;
};

void web_fetch_init(void);
void web_fetch_close_idle(void);
void web_fetch_set_poll(int (*poll_fn)(void));
void web_fetch_set_proxy(const char *host, u16 port, int mode);
void web_fetch_get_proxy(char *host, int host_cap, u16 *port, int *mode);

/* Normalize user input ("example.com", "4:/index.html", "search terms") into a full URL */
void web_url_from_input(const char *input, char *out, int cap);

/* Resolve `href` relative to `base_url` into `out` (1 ok, 0 invalid/too long) */
int web_url_resolve(const char *base_url, const char *href, char *out, int cap);

/* Extract hostname from URL into `host` */
void web_url_host(const char *url, char *host, int cap);

/* Percent-encode form component (`space_plus`: 1 encodes ' ' as '+') */
int web_url_encode(const char *s, char *out, int cap, int space_plus);

/* The Invidious server YouTube links go to (0 / "": the default); the one in use */
void web_video_site_set(const char *host);
const char *web_video_site(void);
/* A youtube.com / youtu.be URL as the Invidious server's (`out`): 1, 0 not a YouTube URL */
int web_youtube_rewrite(const char *url, char *out, int cap);

/* Cookie access for document.cookie & HTTP headers */
void web_cookie_clear(void);
void web_cookie_set(const char *url, const char *set_cookie_line);
int  web_cookie_header(const char *url, char *out, int cap);

/* The session cache: a page's styles, scripts and images (requests with dest "style", "script" or "image",
   GET, a 200 answer up to 512 KB) kept in `mem` (`size` bytes; 0: none) for 10 minutes, the oldest given up
   first -- the next page of a site takes them from RAM.  Pages themselves are always fetched. */
void web_fetch_set_cache(void *mem, u32 size);
u32  web_fetch_cache_hits(void);        /* answers taken from it since the start */

/* Execute synchronous (poll-driven) fetch; returns 1 if response data was obtained, 0 on error */
int web_fetch(const struct web_request *req, struct web_response *resp);

#endif
