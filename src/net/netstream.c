/* netstream.c: a file on a web server read as a stream -- the video player's (av.c) source for 'play
   http://...' and 'play https://...' (and the browser's video links).

   Each request is a GET with a Range header from the byte wanted (the server's 206 says where it starts and,
   after the '/', how long the file is; a 200 is the whole file from its first byte), "Connection: close".
   A seek forward by up to NS_SKIP_MAX is read through (an .mp4's video samples sit between its sound's: the
   sound's bytes are skipped that way, without a new TLS handshake); a seek further, or back, is a new request
   from there.  Redirects are followed (YouTube's video servers' URLs, from an Invidious proxy, are 2-3 KB long:
   NS_URL_MAX); chunked bodies are taken apart.  One connection at a time (tls.c has one TLS session). */
#include "hw.h"

void web_fetch_close_idle(void);        /* (web_fetch.c: the browser's kept connection closed) */

#define NS_URL_MAX    4096
#define NS_LINE_MAX   4096
#define NS_HOST_MAX   128
#define NS_SKIP_MAX   (4u << 20)        /* a seek forward up to 4 MB: read on */
#define NS_IDLE_MS    15000u            /* no data for 15 s: given up */
#define NS_CONNECT_MS 10000u
#define NS_REDIRECTS  8
/* what the player says it is: what it is (the browser says Firefox; this is not the browser) */
#define NS_AGENT      "AliApp/4 (ALi set-top box video player)"

static struct {
    char url[NS_URL_MAX];               /* the file's URL (after redirects) */
    char line[NS_LINE_MAX];             /* a response header line */
    char host[NS_HOST_MAX];
    int c, have_c, tls, open;           /* the connection (tcp.c's number; have_c: there is one), over TLS, a
                                           body being read */
    u64 pos;                            /* the file's byte read next */
    u64 size;                           /* the file's length (0: not said) */
    u64 body_left;                      /* the response body's bytes to come (~0: until the server closes) */
    int chunked, chunk_end;             /* chunked transfer coding; its last (0-size) chunk seen */
    u32 chunk_left;
    u32 requests;                       /* (for the player's report) */
    u64 starved_since;                  /* asked for bytes in vain since then (0: data came last time) */
    int (*poll)(void);                  /* the caller's: the network serviced, 1 = stop (0: Ctrl-C on the UART) */
} ns;                                   /* (.bss: no initialiser, or its 12 KB would be in the image) */

static int ns_len(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static int ns_lo(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int ns_starts_ci(const char *s, const char *p)
{
    for (; *p; s++, p++)
        if (ns_lo((u8)*s) != ns_lo((u8)*p))
            return 0;
    return 1;
}

static void ns_copy(char *to, const char *from, int cap)
{
    int i = 0;
    for (; i < cap - 1 && from[i]; i++)
        to[i] = from[i];
    to[i] = 0;
}

int net_stream_is_url(const char *s)
{
    return s && (ns_starts_ci(s, "http://") || ns_starts_ci(s, "https://"));
}

void net_stream_set_poll(int (*fn)(void))
{
    ns.poll = fn;
}

u32 net_stream_requests(void)
{
    return ns.requests;
}

/* a wait's step: the network serviced, keys looked at: 1 = stop */
static int ns_wait_step(void)
{
    if (ns.poll)
        return ns.poll();
    eth_service();
    return uart_getc() == 3;
}

/* the connection given up (mid-body: reset, so the server stops sending) */
static void ns_drop(void)
{
    if (ns.have_c) {
        if (ns.tls)
            tls_end();
        if (ns.open && (ns.body_left || ns.chunked))
            tcp_abort(ns.c);
        else
            tcp_close(ns.c);
    }
    ns.have_c = 0;
    ns.open = 0;
}

/* up to max bytes of the response as they come: bytes, 0 the end (closed), -1 failed (said), -2 none now
   (wait 0) */
static int ns_raw(u8 *buf, int max, int wait)
{
    u64 since = now_ms();
    for (;;) {
        int k;
        if (ns.tls) {                   /* (not waiting: whole TLS records only -- tls_read would wait for the rest
                                           of one, up to 16 KB, while the player's pictures are due) */
            k = wait ? tls_read(buf, max) : tls_read_nowait(buf, max);
            if (k == -1) {
                uprintf("play: reading from the server: %s\n", tls_why());
                return -1;
            }
        } else {
            k = tcp_recv(ns.c, buf, max);
            if (k <= 0) {
                int st = tcp_status(ns.c);
                if (st == TCP_FAILED) {
                    uprintf("play: reading from the server: %s\n", tcp_why(ns.c));
                    return -1;
                }
                k = st != TCP_OPEN && !tcp_unread(ns.c) ? 0 : -2;
            }
        }
        if (k >= 0) {
            ns.starved_since = 0;
            return k;
        }
        /* nothing here yet: given up after NS_IDLE_MS of asking in vain */
        u64 now = now_ms();
        if (!ns.starved_since)
            ns.starved_since = now;
        if (now - (wait ? since : ns.starved_since) > NS_IDLE_MS) {
            uprintf("play: no data from the server for %u s\n", NS_IDLE_MS / 1000);
            return -1;
        }
        if (ns_wait_step())
            return -1;              /* (stopped: the caller says so) */
        if (!wait)
            return -2;
    }
}

/* a response line (CRLF taken off) into ns.line, the rest of a longer one read and dropped: its length, -1 */
static int ns_read_line(void)
{
    int n = 0;
    for (;;) {
        u8 b;
        int k = ns_raw(&b, 1, 1);
        if (k <= 0) {
            if (!k)
                uprintf("play: the server closed the connection in its answer's header\n");
            return -1;
        }
        if (b == '\n')
            break;
        if (n < NS_LINE_MAX - 1)
            ns.line[n++] = (char)b;
    }
    if (n && ns.line[n - 1] == '\r')
        n--;
    ns.line[n] = 0;
    return n;
}

static u64 ns_number(const char *p, int hex, const char **end)
{
    u64 v = 0;
    for (;; p++) {
        int c = ns_lo((u8)*p), d = c >= '0' && c <= '9' ? c - '0' : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (d < 0)
            break;
        v = v * (hex ? 16u : 10u) + (u32)d;
    }
    if (end)
        *end = p;
    return v;
}

static const char *ns_skip_spaces(const char *p)
{
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

/* the URL's parts: TLS, host, port, the path's start in url: 1, 0 not an http(s) URL */
static int ns_split(const char *url, int *tls, char *host, int cap, u16 *port, const char **path)
{
    const char *p;
    if (ns_starts_ci(url, "https://")) {
        *tls = 1;
        *port = 443;
        p = url + 8;
    } else if (ns_starts_ci(url, "http://")) {
        *tls = 0;
        *port = 80;
        p = url + 7;
    } else
        return 0;
    int n = 0;
    while (*p && *p != '/' && *p != ':' && *p != '?' && *p != '#') {
        if (n < cap - 1)
            host[n++] = *p;
        p++;
    }
    host[n] = 0;
    if (*p == ':') {
        *port = (u16)ns_number(p + 1, 0, &p);
        if (!*port)
            return 0;
    }
    *path = *p == '/' || *p == '?' ? p : "/";
    return n > 0;
}

/* `loc` (a Location header: absolute, "//host/...", "/path" or relative to the current path) as ns.url: 1, 0 */
static int ns_follow(const char *loc)
{
    static char next[NS_URL_MAX];
    int n = 0;
    if (net_stream_is_url(loc)) {
        ns_copy(next, loc, sizeof(next));
    } else if (loc[0] == '/' && loc[1] == '/') {
        n = ns_starts_ci(ns.url, "https:") ? 6 : 5;
        for (int i = 0; i < n; i++)
            next[i] = ns.url[i];
        ns_copy(next + n, loc, (int)sizeof(next) - n);
    } else {
        /* the origin ("scheme://host[:port]"), then the path */
        const char *p = ns.url + (ns_starts_ci(ns.url, "https://") ? 8 : 7);
        while (*p && *p != '/' && *p != '?' && *p != '#')
            p++;
        n = (int)(p - ns.url);
        if (loc[0] != '/') {            /* (relative: the current path up to its last '/') */
            const char *q = p, *slash = 0;
            while (*q && *q != '?' && *q != '#') {
                if (*q == '/')
                    slash = q;
                q++;
            }
            if (slash)
                n = (int)(slash + 1 - ns.url);
        }
        if (n >= NS_URL_MAX - 2)
            return 0;
        for (int i = 0; i < n; i++)
            next[i] = ns.url[i];
        if (loc[0] != '/' && next[n - 1] != '/')
            next[n++] = '/';
        ns_copy(next + n, loc, (int)sizeof(next) - n);
    }
    if (ns_len(next) >= NS_URL_MAX - 1)
        return 0;
    ns_copy(ns.url, next, sizeof(ns.url));
    return 1;
}

/* the request's text sent: 1, 0 (said) */
static int ns_send(const char *s, int n)
{
    if (ns.tls) {
        if (tls_write(s, n) < 0) {
            uprintf("play: sending the request: %s\n", tls_why());
            return 0;
        }
        return 1;
    }
    u64 since = now_ms();
    while (n > 0) {
        int k = tcp_send(ns.c, s, n);
        if (k > 0) {
            tcp_push(ns.c);
            s += k;
            n -= k;
            since = now_ms();
            continue;
        }
        if (tcp_status(ns.c) != TCP_OPEN) {
            uprintf("play: sending the request: the connection closed\n");
            return 0;
        }
        if (now_ms() - since > NS_IDLE_MS || ns_wait_step()) {
            uprintf("play: sending the request: timed out or stopped\n");
            return 0;
        }
    }
    return 1;
}

static int ns_add(char *to, int at, int cap, const char *s)
{
    while (*s && at < cap - 1)
        to[at++] = *s++;
    to[at] = 0;
    return at;
}

/* (decimal digits by subtraction: no 64-bit division without libgcc) */
static int ns_add_u64(char *to, int at, int cap, u64 v)
{
    u64 p = 10000000000000000000ull;
    int started = 0;
    for (;;) {
        int d = 0;
        while (v >= p) {
            v -= p;
            d++;
        }
        if ((d || started || p == 1) && at < cap - 1) {
            to[at++] = (char)('0' + d);
            started = 1;
        }
        if (p == 1)
            break;
        u64 q = 1;                      /* (p / 10, by search: p is a power of ten) */
        while (q * 10u < p)
            q *= 10u;
        p = q;
    }
    to[at] = 0;
    return at;
}

/* a connection to ns.url's server and a GET from byte `from` (redirects followed): 1 (ns.pos where the body
   starts, ns.size), 0 failed (said) */
static int ns_request(u64 from)
{
    ns.starved_since = 0;
    for (int hop = 0; hop <= NS_REDIRECTS; hop++) {
        ns_drop();
        int tls;
        u16 port;
        const char *path;
        if (!ns_split(ns.url, &tls, ns.host, sizeof(ns.host), &port, &path)) {
            uprintf("play: not an http:// or https:// URL\n");
            return 0;
        }
        u8 ip[4];
        if (!eth_parse_ip(ns.host, ip)) {
            if (!eth_ready()) {
                uprintf("play: the network has no address (DHCP)\n");
                return 0;
            }
            if (!eth_lookup(ns.host, ip, "play"))
                return 0;
        }
        int c = tcp_connect(ip, port);
        if (c < 0) {
            uprintf("play: no route to %s\n", ns.host);
            return 0;
        }
        u64 t0 = now_ms();
        while (tcp_status(c) == TCP_CONNECTING) {
            if (now_ms() - t0 > NS_CONNECT_MS || ns_wait_step()) {
                uprintf("play: connecting to %s: timed out or stopped\n", ns.host);
                tcp_abort(c);
                return 0;
            }
        }
        if (tcp_status(c) != TCP_OPEN) {
            uprintf("play: connecting to %s: %s\n", ns.host, tcp_why(c));
            tcp_abort(c);
            return 0;
        }
        ns.c = c;
        ns.have_c = 1;
        ns.tls = tls;
        if (tls && !tls_begin_quiet(c, ns.host, 1, 1)) {
            uprintf("play: TLS with %s: %s\n", ns.host, tls_why());
            tcp_abort(c);
            ns.have_c = 0;
            return 0;
        }
        if (tls)
            tls_set_idle(NS_IDLE_MS);   /* (its waiting reads: the header, the first bytes) */
        /* the request (its target can be 3 KB: sent in pieces) */
        static char head[512];
        int at = ns_add(head, 0, sizeof(head), "GET ");
        if (!ns_send(head, at) || !ns_send(path, ns_len(path)))
            return 0;
        at = ns_add(head, 0, sizeof(head), " HTTP/1.1\r\nHost: ");
        at = ns_add(head, at, sizeof(head), ns.host);
        if (port != (tls ? 443 : 80)) {
            at = ns_add(head, at, sizeof(head), ":");
            at = ns_add_u64(head, at, sizeof(head), port);
        }
        at = ns_add(head, at, sizeof(head), "\r\nUser-Agent: " NS_AGENT "\r\nAccept: */*\r\nRange: bytes=");
        at = ns_add_u64(head, at, sizeof(head), from);
        at = ns_add(head, at, sizeof(head), "-\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n");
        if (!ns_send(head, at))
            return 0;
        /* the answer's header */
        if (ns_read_line() < 0)
            return 0;
        if (!ns_starts_ci(ns.line, "HTTP/")) {
            uprintf("play: not an HTTP answer from %s\n", ns.host);
            return 0;
        }
        const char *p = ns.line;
        while (*p && *p != ' ')
            p++;
        int status = (int)ns_number(ns_skip_spaces(p), 0, 0);
        u64 length = ~0ull, range_from = 0, total = 0;
        int chunked = 0, moved = 0;
        for (;;) {
            int n = ns_read_line();
            if (n < 0)
                return 0;
            if (!n)
                break;
            if (ns_starts_ci(ns.line, "content-length:"))
                length = ns_number(ns_skip_spaces(ns.line + 15), 0, 0);
            else if (ns_starts_ci(ns.line, "transfer-encoding:"))
                chunked = ns_starts_ci(ns_skip_spaces(ns.line + 18), "chunked");
            else if (ns_starts_ci(ns.line, "content-range:")) {
                const char *q = ns_skip_spaces(ns.line + 14);
                if (ns_starts_ci(q, "bytes "))
                    q = ns_skip_spaces(q + 6);
                range_from = ns_number(q, 0, &q);
                while (*q && *q != '/')
                    q++;
                if (*q == '/' && q[1] >= '0' && q[1] <= '9')
                    total = ns_number(q + 1, 0, 0);
            } else if (ns_starts_ci(ns.line, "location:") && (status == 301 || status == 302 || status == 303 ||
                                                               status == 307 || status == 308)) {
                if (!ns_follow(ns_skip_spaces(ns.line + 9))) {
                    uprintf("play: a redirect too long to follow\n");
                    return 0;
                }
                moved = 1;
            }
        }
        if (moved)
            continue;
        if (status == 200 || status == 206)
            ns.requests++;
        if (status == 200) {
            ns.pos = 0;                 /* (the whole file: the caller reads on to the byte it wanted) */
            ns.size = length != ~0ull ? length : 0;
        } else if (status == 206) {
            ns.pos = range_from;
            if (total)
                ns.size = total;
        } else if (status == 416 && from && ns.size && from >= ns.size) {
            ns.pos = from;              /* (asked at the end: nothing more) */
            ns.body_left = 0;
            ns.chunked = 0;
            ns.open = 1;
            return 1;
        } else {
            uprintf("play: %s answered HTTP %d\n", ns.host, status);
            return 0;
        }
        ns.body_left = chunked ? ~0ull : length;
        ns.chunked = chunked;
        ns.chunk_left = 0;
        ns.chunk_end = 0;
        ns.open = 1;
        return 1;
    }
    uprintf("play: more than %d redirects\n", NS_REDIRECTS);
    return 0;
}

int net_stream_open(const char *url, u64 *size)
{
    net_stream_close();
    web_fetch_close_idle();             /* (the browser's kept connection: tls.c has one session) */
    if (ns_len(url) >= NS_URL_MAX) {
        uprintf("play: the URL is too long\n");
        return -1;
    }
    ns_copy(ns.url, url, sizeof(ns.url));
    ns.size = 0;
    ns.requests = 0;
    if (!ns_request(0)) {
        ns_drop();
        return -1;
    }
    *size = ns.size ? ns.size : 1ull << 40;     /* (not said: "long") */
    return 0;
}

u64 net_stream_seek(u64 pos)
{
    if (ns.open && pos >= ns.pos && pos - ns.pos <= NS_SKIP_MAX)
        return ns.pos;                  /* (read on to it) */
    if (!ns_request(pos)) {
        ns_drop();
        return ~0ull;
    }
    return ns.pos;
}

int net_stream_read(u8 *buf, u32 max, int wait)
{
    if (!ns.open)
        return -1;
    if (!ns.body_left || ns.chunk_end)
        return 0;
    if (ns.chunked && !ns.chunk_left) {
        if (!wait && ns.tls && !tls_available() && !tcp_unread(ns.c) && tcp_status(ns.c) == TCP_OPEN) {
            (void)ns_wait_step();
            return -2;
        }
        int n = ns_read_line();
        if (n == 0)                     /* (the CRLF after the chunk before) */
            n = ns_read_line();
        if (n < 0)
            return -1;
        ns.chunk_left = (u32)ns_number(ns_skip_spaces(ns.line), 1, 0);
        if (!ns.chunk_left) {
            ns.chunk_end = 1;
            return 0;
        }
    }
    u32 want = max;
    if (ns.chunked && want > ns.chunk_left)
        want = ns.chunk_left;
    if (ns.body_left != ~0ull && want > ns.body_left)
        want = (u32)ns.body_left;
    int k = ns_raw(buf, (int)want, wait);
    if (k == 0 && ns.body_left != ~0ull && !ns.chunked) {
        uprintf("play: the server ended the file %u bytes early\n", (u32)ns.body_left);
        return -1;
    }
    if (k <= 0)
        return k;
    ns.pos += (u32)k;
    if (ns.body_left != ~0ull)
        ns.body_left -= (u32)k;
    if (ns.chunked)
        ns.chunk_left -= (u32)k;
    return k;
}

void net_stream_close(void)
{
    ns_drop();
}
