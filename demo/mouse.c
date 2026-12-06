/* A USB mouse: a pointer on the TV, and painting with it.

   usb.c finds a mouse while it enumerates (an interface of class 3 = HID,
   subclass 1 = boot, protocol 2 = mouse) and starts it here: SET_PROTOCOL
   selects the boot protocol -- reports of the buttons (bit 0 left, 1 right,
   2 middle) and the X and Y movement as signed bytes, a wheel byte after
   them on most mice -- and SET_IDLE(0) asks for a report only when something
   changes.  The controller's endpoint D polls its interrupt endpoint by
   itself (usb.c, usb_epd_*), so the keyboard keeps endpoint B and a stick's
   transfers disturb neither; only when endpoint D polls another device does
   the mouse take turns with the keyboard on endpoint B (usb_int_*: slot 1),
   which behind a hub loses reports.  Like the keyboard tried, the A4Tech
   mouse tried answers GET_REPORT with nonsense.

   The pointer is an arrow drawn over the picture (gfx.c keeps what it
   covers and takes it away before anything is drawn under it).  With the
   left button held it paints; the right button picks the next colour; the
   wheel is told.  Every button going down or up is told on the UART with the
   pointer's place: '[usb] mouse: left down at 640,360'.  While the explorer
   is on the TV (explorer.c) the buttons and the wheel are its own: no
   painting, nothing told. */
#include "hw.h"
#include "browser.h"

#define SLOT 1                          /* (usb.c's slots for interrupt endpoints) */
#define BRUSH 5

static int active, armed;
static int via_d;                       /* read through endpoint D (else endpoint B's turns) */
static u8 device, iface, ep, every;     /* every: its endpoint's interval (bInterval) */
static u16 ep_size;
static int x, y;                        /* the pointer */
static u8 buttons;
static int paint_x, paint_y;            /* where the last paint was put */
static int colour;
static u32 reports, errors, clicks;
static u32 in_row;                      /* failures since the last report (failed) */
/* while it moves (reports less than 500 ms apart): their time, how many, the gaps over 30 ms, the longest */
static u32 moving_ms, moving_reports, gaps_over_30, longest_gap;
static u32 drops_before;               /* the slot's drops when this mouse started (they count on across mice) */
static char last_error[72];
static int wheel;
static u64 retry_at;
static char message[96];

/* HID Report Descriptor layout for full wheel support in Report Protocol (SET_PROTOCOL 1) */
static u8 hid_parsed, hid_has_wheel, hid_mode;
static u8 hid_rep_id, hid_min_bytes, hid_total_bytes;
static short hid_btn_bit, hid_btn_sz;
static short hid_x_bit, hid_x_sz;
static short hid_y_bit, hid_y_sz;
static short hid_w_bit, hid_w_sz;
static u8 last_raw[8], last_raw_n;

static int parse_hid_mouse_desc(const u8 *d, int len)
{
    u32 upage = 0, rsize = 0, rcount = 0;
    u8 cur_id = 0, locked_id = 0;
    int bit_pos = 0, locked = 0;
    u32 usages[16];
    int ucnt = 0, has_mm = 0;
    u32 umin = 0, umax = 0;

    short btn_bit = -1, btn_sz = 0;
    short x_bit = -1,   x_sz = 0;
    short y_bit = -1,   y_sz = 0;
    short w_bit = -1,   w_sz = 0;

    int i = 0;
    while (i < len) {
        u8 b = d[i++];
        if (b == 0xFE) {
            if (i >= len) break;
            int skip = d[i];
            i += 2 + skip;
            continue;
        }
        int dlen = (b & 3) == 3 ? 4 : (b & 3);
        int type = (b >> 2) & 3;
        int tag  = (b >> 4) & 15;
        if (i + dlen > len) break;
        u32 uval = 0;
        for (int k = 0; k < dlen; k++)
            uval |= (u32)d[i + k] << (k * 8);
        i += dlen;

        if (type == 1) { /* Global */
            if (tag == 0) upage = uval;
            else if (tag == 7) rsize = uval;
            else if (tag == 8) {
                if (locked && (u8)uval != locked_id) break;
                if ((u8)uval != cur_id) {
                    cur_id = (u8)uval;
                    bit_pos = 0;
                    btn_bit = x_bit = y_bit = w_bit = -1;
                    btn_sz = x_sz = y_sz = w_sz = 0;
                }
            } else if (tag == 9) rcount = uval;
        } else if (type == 2) { /* Local */
            if (tag == 0 && ucnt < 16) usages[ucnt++] = uval;
            else if (tag == 1) { umin = uval; has_mm = 1; }
            else if (tag == 2) { umax = uval; has_mm = 1; }
        } else if (type == 0) { /* Main */
            if (tag == 8) { /* Input */
                if (uval & 1u) { /* Constant padding */
                    bit_pos += (int)(rsize * rcount);
                } else {
                    for (u32 k = 0; k < rcount; k++) {
                        u32 u = 0;
                        if (has_mm) u = (umin + k <= umax) ? (umin + k) : umax;
                        else if (ucnt > 0) u = usages[k < (u32)ucnt ? k : (u32)(ucnt - 1)];
                        u32 pg = (u > 0xFFFFu) ? (u >> 16) : upage;
                        u32 id = u & 0xFFFFu;
                        if (pg == 0x09 && rsize == 1 && btn_sz < 8) {
                            if (btn_bit < 0) btn_bit = (short)bit_pos;
                            btn_sz++;
                        } else if (pg == 0x01 && id == 0x30 && x_bit < 0) {
                            x_bit = (short)bit_pos; x_sz = (short)rsize;
                        } else if (pg == 0x01 && id == 0x31 && y_bit < 0) {
                            y_bit = (short)bit_pos; y_sz = (short)rsize;
                        } else if (pg == 0x01 && id == 0x38 && w_bit < 0) {
                            w_bit = (short)bit_pos; w_sz = (short)rsize;
                        }
                        bit_pos += (int)rsize;
                    }
                    if (x_bit >= 0 && y_bit >= 0 && w_bit >= 0) {
                        locked = 1;
                        locked_id = cur_id;
                    }
                }
            }
            ucnt = 0;
            has_mm = 0;
        }
    }
    if (x_bit >= 0 && y_bit >= 0 && w_bit >= 0 &&
        x_sz >= 8 && x_sz <= 16 && y_sz >= 8 && y_sz <= 16 && w_sz >= 8 && w_sz <= 16) {
        hid_rep_id = locked_id;
        hid_btn_bit = btn_bit; hid_btn_sz = btn_sz;
        hid_x_bit = x_bit;     hid_x_sz = x_sz;
        hid_y_bit = y_bit;     hid_y_sz = y_sz;
        hid_w_bit = w_bit;     hid_w_sz = w_sz;
        int end_bit = w_bit + w_sz;
        if (x_bit + x_sz > end_bit) end_bit = x_bit + x_sz;
        if (y_bit + y_sz > end_bit) end_bit = y_bit + y_sz;
        hid_min_bytes = (u8)((hid_rep_id ? 1 : 0) + (end_bit + 7) / 8);
        hid_total_bytes = (u8)((hid_rep_id ? 1 : 0) + (bit_pos + 7) / 8);
        return 1;
    }
    return 0;
}

static u8 hid_bits_u8(const u8 *p, int n, int bit_off, int bit_sz)
{
    if (bit_off < 0 || bit_sz <= 0) return 0;
    u8 out = 0;
    for (int b = 0; b < bit_sz && b < 8; b++) {
        int pos = bit_off + b;
        if ((pos >> 3) < n && ((p[pos >> 3] >> (pos & 7)) & 1u))
            out |= (u8)(1u << b);
    }
    return out;
}

static int hid_bits_s16(const u8 *p, int n, int bit_off, int bit_sz)
{
    if (bit_off < 0 || bit_sz <= 0 || bit_sz > 16 || (bit_off + bit_sz + 7) / 8 > n)
        return 0;
    u32 raw = 0;
    for (int b = 0; b < bit_sz; b++) {
        int pos = bit_off + b;
        if ((p[pos >> 3] >> (pos & 7)) & 1u)
            raw |= 1u << b;
    }
    if (raw & (1u << (bit_sz - 1)))
        raw |= ~((1u << bit_sz) - 1u);
    return (int)(s32)raw;
}

static const u16 colours[] = {
    RGB(255, 230, 120), RGB(255, 80, 80), RGB(90, 220, 90), RGB(90, 160, 255), RGB(255, 255, 255),
    RGB(255, 140, 0),
};
static const char *const colour_names[] = {"yellow", "red", "green", "blue", "white", "orange"};

int mouse_active(void)
{
    return active;
}

u8 mouse_device(void)
{
    return active ? device : 0;
}

static void disarm(void)
{
    if (armed) {
        if (via_d)
            usb_epd_close();
        else
            usb_int_close(SLOT);
    }
    armed = 0;
}

void mouse_stop(void)
{
    if (active)
        disarm();
    active = 0;
    gfx_cursor(0, 0, 0);
}

/* after SET_CONFIGURATION: the mouse's device, interface and interrupt
   endpoint (its packet size and interval); a line saying so */
const char *mouse_start(u8 address, u8 interface, u8 endpoint, u16 size, u8 interval)
{
    device = address;
    iface = interface;
    ep = endpoint;
    every = interval ? interval : 10;
    via_d = 1;
    ep_size = size ? size : 8;
    if (ep_size > USB_DMA_SIZE)
        ep_size = USB_DMA_SIZE;
    /* Read native Report-Protocol descriptor while still in power-on Report Protocol (before SET_PROTOCOL 0) */
    {
        u8 desc[192];
        int dn = usb_request(device, 0x81, 0x06, 0x2200, iface, desc, sizeof(desc), 200);
        hid_has_wheel = (dn > 16 && parse_hid_mouse_desc(desc, dn)) ? 1 : 0;
        hid_parsed = hid_has_wheel;
    }
    int proto = usb_request(device, 0x21, 0x0B, 0, iface, 0, 0, 100);    /* SET_PROTOCOL: boot */
    int idle = usb_request(device, 0x21, 0x0A, 0, iface, 0, 0, 100);     /* SET_IDLE: only on a change */
    x = SCREEN_W / 2;
    y = SCREEN_H / 2;
    buttons = 0;
    reports = errors = clicks = in_row = 0;
    moving_ms = moving_reports = gaps_over_30 = longest_gap = 0;
    drops_before = usb_int_drops(SLOT);
    last_error[0] = 0;
    wheel = 0;
    colour = 0;
    hid_mode = 0;
    last_raw_n = 0;
    active = 1;
    armed = 0;
    retry_at = now_ms();
    gfx_cursor(x, y, 1);
    /* (a refused SET_IDLE is harmless: a mouse reports changes anyway -- the PixArt 093a:2510 tried refuses it) */
    usnprintf(message, sizeof(message), "mouse on interface %u: boot protocol%s%s; the pointer is on the TV", iface,
              proto < 0 ? " NOT set" : "", idle < 0 ? "" : ", SET_IDLE set");
    return message;
}

static const char *button_name(u8 bit)
{
    return bit == 1 ? "left" : bit == 2 ? "right" : bit == 4 ? "middle" : "another";
}

/* paint along from the last place to this one (a 5-pixel brush every 2 pixels) */
static void paint_to(int to_x, int to_y)
{
    int dx = to_x - paint_x, dy = to_y - paint_y;
    int steps = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy) ? (dx < 0 ? -dx : dx) : (dy < 0 ? -dy : dy);
    steps = steps / 2 + 1;
    for (int i = 1; i <= steps; i++) {
        int px = paint_x + dx * i / steps, py = paint_y + dy * i / steps;
        gfx_fill(px - BRUSH / 2, py - BRUSH / 2, BRUSH, BRUSH, colours[colour]);
    }
    paint_x = to_x;
    paint_y = to_y;
}

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* a report: the pointer moved, buttons; a line to show (a button) or 0 */
static u64 last_report_at;

/* the mouse is moving (a report in the last half second) and read through endpoint B: eth.c reads its frames
   less often then, and only between its reports -- each read there ends the mouse's IN, and behind a hub a
   report caught half way is lost (on the box with frames read every 20 ms: 17 of about 40) */
int mouse_moving_on_b(void)
{
    return active && !via_d && reports && now_ms() - last_report_at < 500;
}

void mouse_set_report_mode(int on)
{
    if (!active)
        return;
    /* Pause autonomous Endpoint D polling for < 3 ms during Single-TT HID control requests */
    u8 saved_per = REG8(USB_BASE + 0x2Bu);
    REG8(USB_BASE + 0x2Bu) = (u8)(saved_per & ~0x08u);
    delay_us(250);

    if (on) {
        if (!hid_mode) {
            disarm();
            if (usb_request(device, 0x21, 0x0B, 1, iface, 0, 0, 100) >= 0) {
                (void)usb_request(device, 0x21, 0x0A, 0, iface, 0, 0, 100); /* SET_IDLE(0): report changes only */
                /* Re-read descriptor AFTER SET_PROTOCOL(1) if needed so dual-table mice give true 12-bit layout */
                if (!hid_parsed || hid_x_sz == 8) {
                    u8 desc[192];
                    int n = usb_request(device, 0x81, 0x06, 0x2200, iface, desc, sizeof(desc), 200);
                    if (n > 16 && parse_hid_mouse_desc(desc, n)) {
                        hid_has_wheel = 1;
                        hid_parsed = 1;
                    }
                }
                if (hid_has_wheel) {
                    (void)usb_clear_halt(device, ep);
                    hid_mode = 1;
                } else {
                    (void)usb_request(device, 0x21, 0x0B, 0, iface, 0, 0, 100);
                    (void)usb_request(device, 0x21, 0x0A, 0, iface, 0, 0, 100);
                    (void)usb_clear_halt(device, ep);
                }
            }
            retry_at = now_ms();
        }
    } else if (hid_mode) {
        disarm();
        (void)usb_request(device, 0x21, 0x0B, 0, iface, 0, 0, 100);
        (void)usb_request(device, 0x21, 0x0A, 0, iface, 0, 0, 100);
        (void)usb_clear_halt(device, ep);
        hid_mode = 0;
        retry_at = now_ms();
    }
    REG8(USB_BASE + 0x2Bu) = saved_per;
}

static const char *on_report(const u8 *r, int n)
{
    /* In HID Report Protocol, ignore non-mouse vendor/consumer Report IDs (e.g. A4Tech Report ID 4) */
    if (hid_mode && n >= hid_min_bytes && hid_rep_id && r[0] != hid_rep_id)
        return 0;

    last_raw_n = (u8)(n > 8 ? 8 : (n > 0 ? n : 0));
    for (int i = 0; i < (int)last_raw_n; i++)
        last_raw[i] = r[i];

    const char *say = 0;
    u64 now = now_ms();
    u32 gap = (u32)(now - last_report_at);
    if (reports && gap < 500) {
        moving_ms += gap;
        moving_reports++;
        gaps_over_30 += gap > 30;
        longest_gap = gap > longest_gap ? gap : longest_gap;
    }
    reports++;
    in_row = 0;
    last_report_at = now;
    if (n < 3)
        return 0;

    u8 rep_btn;
    int dx, dy, step;
    if (hid_mode && n >= hid_min_bytes) {
        const u8 *pay = hid_rep_id ? (r + 1) : r;
        int pay_n = hid_rep_id ? (n - 1) : n;
        if (!hid_rep_id && hid_x_sz == 8 && hid_y_sz == 8 && hid_x_bit == 8 &&
            pay_n > (int)hid_total_bytes && (pay_n == 5 || pay_n == 6)) {
            /* Logitech 5/6-byte 12-bit packed report ([btn, X_lo8, Y_lo4:X_hi4, Y_hi8, Wheel, ...]) */
            rep_btn = pay[0];
            s32 rx = (s32)((u32)pay[1] | (((u32)pay[2] & 0x0Fu) << 8));
            if (rx & 0x800) rx -= 0x1000;
            s32 ry = (s32)(((u32)pay[2] >> 4) | ((u32)pay[3] << 4));
            if (ry & 0x800) ry -= 0x1000;
            dx = (int)rx;
            dy = (int)ry;
            step = (signed char)pay[4];
        } else {
            rep_btn = hid_bits_u8(pay, pay_n, hid_btn_bit, hid_btn_sz);
            dx = hid_bits_s16(pay, pay_n, hid_x_bit, hid_x_sz);
            dy = hid_bits_s16(pay, pay_n, hid_y_bit, hid_y_sz);
            step = hid_bits_s16(pay, pay_n, hid_w_bit, hid_w_sz);
        }
        if (step < -15 || step > 15) step = 0;
    } else {
        rep_btn = r[0];
        dx = (signed char)r[1];
        dy = (signed char)r[2];
        step = n >= 4 && r[3] && (signed char)r[3] >= -15 && (signed char)r[3] <= 15 ? (signed char)r[3] : 0;
    }
    /* a little acceleration: fast movements count double */
    if (dx > 6 || dx < -6)
        dx *= 2;
    if (dy > 6 || dy < -6)
        dy *= 2;
    x = clamp(x + dx, 0, SCREEN_W - 1);
    y = clamp(y + dy, 0, SCREEN_H - 1);
    /* the explorer or browser on the TV takes the buttons and the wheel: no painting, no lines on the UART */
    int explorer = explorer_shown() || browser_shown();
    if (step) {
        wheel += step;
        usnprintf(message, sizeof(message), "mouse: wheel %d (%d in all) at %d,%d", step, wheel, x, y);
        say = explorer ? 0 : message;
    }
    u8 changed = (u8)(rep_btn ^ buttons);
    /* (painting is the test screen's; the console's text would cover it) */
    int paint = !gfx_view_console() && !explorer;
    if (paint && (buttons & 1) && (rep_btn & 1))
        paint_to(x, y);
    for (u8 bit = 1; bit <= 4; bit <<= 1)
        if (changed & bit) {
            int down = (rep_btn & bit) != 0;
            if (down)
                clicks++;
            if (paint && bit == 1 && down) {    /* the left button: painting begins here */
                paint_x = x;
                paint_y = y;
                paint_to(x, y);
            }
            if (bit == 2 && down && !explorer)
                colour = (colour + 1) % (int)(sizeof(colours) / sizeof(colours[0]));
            usnprintf(message, sizeof(message), "mouse: %s %s at %d,%d%s%s", button_name(bit), down ? "down" : "up",
                      x, y, bit == 2 && down ? "; paint colour " : "", bit == 2 && down ? colour_names[colour] : "");
            say = explorer ? 0 : message;
        }
    buttons = rep_btn;
    gfx_cursor(x, y, 1);
    if (browser_shown())
        browser_mouse(x, y, rep_btn, step);
    else
        explorer_mouse(x, y, rep_btn, explorer_shown() ? step : 0);   /* (it follows the buttons when hidden too) */
    return say;
}

/* a token failed (or the set-up did): tried again at once -- behind a hub
   the translator's split transactions fail now and then ('unexpected
   packet', token error 0x10: on the box 19 of 382 reports with a PixArt
   mouse; an EHCI controller tries a transaction three times by itself) --
   and only the third failure in a row waits 200 ms and asks whether it was
   unplugged; a line then */
static const char *failed(u64 now)
{
    const char *text = usb_error_text();
    int i = 0;
    for (; text[i] && i < (int)sizeof(last_error) - 1; i++)
        last_error[i] = text[i];        /* (usb_present's own requests change the text) */
    last_error[i] = 0;
    disarm();
    errors++;
    if (++in_row < 3) {
        retry_at = now;
        return 0;
    }
    retry_at = now + 200;
    if (!usb_present(device)) {
        mouse_stop();
        return 0;                       /* unplugged: usb.c tells */
    }
    if (in_row == 3 || in_row % 50 == 0) {
        usnprintf(message, sizeof(message), "mouse: %s (%u in a row)", last_error, in_row);
        return message;
    }
    return 0;
}

/* endpoint D given to the keyboard (kbd.c): the mouse reads through endpoint B's turns from now on -- a
   report it loses there is a small jump; a keyboard's is a key that repeats until the next one */
void mouse_yield_epd(void)
{
    if (active && via_d && armed) {
        usb_epd_close();
        armed = 0;
    }
    via_d = 0;
}

/* endpoint D is free again (the keyboard that had it stopped: kbd.c): the mouse's reports through it once
   more -- it stayed on endpoint B's turns, the lossy way, until it was plugged in again */
void mouse_retake_epd(void)
{
    if (!active || via_d)
        return;
    disarm();
    via_d = 1;
    retry_at = now_ms();
}

/* every pass of the main loop (after usb_int_poll): its reports; a line to
   show, or 0 */
const char *mouse_poll(void)
{
    if (!active)
        return 0;
    u64 now = now_ms();
    if (!armed) {
        if (now < retry_at)
            return 0;
        if (via_d) {
            int r = usb_epd_open(device, ep, ep_size, every);
            if (r == -2 || (r < 0 && in_row >= 1))
                via_d = 0;              /* endpoint D busy or CLEAR_FEATURE refused: endpoint B's turns */
            else if (r < 0)
                return failed(now);
        }
        if (!via_d)
            usb_int_open(SLOT, device, ep, ep_size, every);
        armed = 1;
    }
    u8 r[USB_DMA_SIZE];
    int n = via_d ? usb_epd_take(r, sizeof(r)) : usb_int_take(SLOT, r, sizeof(r));
    if (n > 0)
        return on_report(r, n);
    if (n == -1)                        /* (endpoint D stopped / the slot is closed) */
        return failed(now);
    return 0;
}

void mouse_show_status(void)
{
    if (!active) {
        uprintf("no USB mouse (plug one in; 'usb' enumerates the port again)\n");
        return;
    }
    uprintf("mouse: device %u, interface %u, interrupt endpoint %02x (%u bytes, every %u ms)\n", device, iface, ep,
            ep_size, every);
    if (via_d) {
        u32 us, got, drops;
        usb_epd_counts(&us, &got, &drops);
        uprintf("  read through endpoint D, polled every %u.%u ms; %u packets, %u dropped for their data toggle\n",
                us / 1000, us % 1000 / 100, got, drops);
    } else {
        uprintf("  read through endpoint B, which disk and network transfers share (endpoint D polls device %u); "
                "%u reports dropped for their data toggle\n", usb_epd_device(), usb_int_drops(SLOT) - drops_before);
    }
    uprintf("  pointer at %d,%d, buttons %02x, wheel %d; paint colour %s\n", x, y, buttons, wheel,
            colour_names[colour]);
    uprintf("  hid: parsed=%u wheel=%u mode=%u min=%u total=%u x=%d:%d y=%d:%d w=%d:%d last(%u)=%02x %02x %02x %02x %02x %02x\n",
            hid_parsed, hid_has_wheel, hid_mode, hid_min_bytes, hid_total_bytes,
            hid_x_bit, hid_x_sz, hid_y_bit, hid_y_sz, hid_w_bit, hid_w_sz,
            last_raw_n, last_raw[0], last_raw[1], last_raw[2], last_raw[3], last_raw[4], last_raw[5]);
    uprintf("  %u reports, %u button presses, %u errors\n", reports, clicks, errors);
    if (errors)
        uprintf("  the last error: %s\n", last_error);
    if (moving_ms >= 1000)
        uprintf("  while it moved: %u reports in %u.%u s (%u a second), %u gaps over 30 ms, the longest %u ms\n",
                moving_reports, moving_ms / 1000, moving_ms % 1000 / 100, moving_reports / (moving_ms / 1000),
                gaps_over_30, longest_gap);
}
