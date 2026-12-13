/* browser.h: Interactive 1280x720 Web Browser UI, navigation controller,
   subresource loader, form submission, DevTools JS console, and explorer/CLI
   integration for ALi S3811 / M3801 firmware.
   Zero static .bss: state lives at BROWSER_STATE_PHYS (0x03D00000, 2 MB). */
#ifndef DEMO_BROWSER_H
#define DEMO_BROWSER_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define BROWSER_STATE_PHYS  0x03D00000u
#define BROWSER_STATE_SIZE  0x00200000u   /* 2 MB */
/* what lives in it: the browser's state (its first 512 KB), tls.c's arena (BearSSL's contexts, the trust
   anchors, the session cache, the record buffer: 256 KB kept), web_fetch's session cache (the rest) */
#define BROWSER_TLS_OFFSET    0x00080000u
#define BROWSER_TLS_SIZE      0x00040000u
#define BROWSER_CACHE_OFFSET  0x000C0000u
#define BROWSER_CACHE_SIZE    (BROWSER_STATE_SIZE - BROWSER_CACHE_OFFSET)

/* Returns 1 while the interactive browser owns the TV screen & USB mouse */
int  browser_shown(void);

/* USB mouse hook called from mouse.c while browser_shown() is nonzero */
void browser_mouse(int x, int y, u8 buttons, int wheel);

/* Returns 1 if filename ends with .html, .htm, or .xhtml */
int  browser_is_html_file(const char *name);

/* Open a local HTML file or URL interactively on the TV (used by explorer.c) */
int  browser_open(const char *url_or_path, u32 max_frames, const char *script);

/* CLI entry point: `browser` / `www` command
   Usage: browser [-f frames] [-s] [-k script] [--proxy host:port|off] [--insecure] [--no-js] [--no-img] [--reader] [url] */
void cmd_browser(int argc, char **argv);

/* 'yt [-i server] [words | -v id | url]': the YouTube URL to open (the browser takes youtube.com to an Invidious
   server, and its videos to the box's player): 0, -1 (usage said) */
int  browser_youtube_url(int argc, char **argv, char *out, int cap);

#endif
