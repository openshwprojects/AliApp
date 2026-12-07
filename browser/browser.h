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

#endif
