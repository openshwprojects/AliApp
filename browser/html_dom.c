/* html_dom.c: HTML5-style forgiving parser, charset & entity decoder,
   CSS selector matcher, and live mutable DOM tree for AliBrowser.
   Zero static .bss: struct dom_doc + transcode scratch live at DOM_ARENA_PHYS. */
#include "html_dom.h"
#include "web_fetch.h"

#ifndef WEB_HOST
#include "hw.h"
#else
#include <stdlib.h>
#include <string.h>
#endif

#define DOM_MAGIC 0x444F4D31u
#define DOM_XCODE_OFFSET 0x00580000u
#define DOM_XCODE_CAP    0x00178000u

typedef char check_dom_arena_fits[(sizeof(struct dom_doc) <= DOM_XCODE_OFFSET &&
                                   DOM_XCODE_OFFSET + DOM_XCODE_CAP <= DOM_ARENA_SIZE) ? 1 : -1];

#ifndef WEB_HOST
struct dom_doc *dom_arena(void)
{
    return (struct dom_doc *)KSEG0(DOM_ARENA_PHYS);
}
static char *dom_xcode_buf(void)
{
    return (char *)KSEG0(DOM_ARENA_PHYS + DOM_XCODE_OFFSET);
}
#else
static struct dom_doc *g_host_dom;
static char *g_host_xcode;
struct dom_doc *dom_arena(void)
{
    if (!g_host_dom) {
        g_host_dom = (struct dom_doc *)calloc(1, sizeof(struct dom_doc));
        g_host_xcode = (char *)malloc(DOM_XCODE_CAP);
    }
    return g_host_dom;
}
static char *dom_xcode_buf(void) { (void)dom_arena(); return g_host_xcode; }
#endif

/* ---- small string helpers ---- */
static int dm_len(const char *s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int dm_lo(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int dm_ws(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static void dm_copy(char *dst, const char *src, int cap)
{
    if (cap <= 0) return;
    int i = 0;
    if (src) {
        for (; src[i] && i < cap - 1; i++)
            dst[i] = src[i];
    }
    dst[i] = 0;
}

static int dm_eq(const char *a, const char *b)
{
    if (!a || !b) return a == b;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int dm_eq_ci(const char *a, const char *b)
{
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (dm_lo((u8)*a++) != dm_lo((u8)*b++))
            return 0;
    }
    return *a == *b;
}

static int dm_eq_ci_n(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (!a[i] || !b[i] || dm_lo((u8)a[i]) != dm_lo((u8)b[i]))
            return 0;
    }
    return 1;
}

static int dm_starts_ci(const char *s, const char *p)
{
    if (!s || !p) return 0;
    while (*p) {
        if (dm_lo((u8)*s++) != dm_lo((u8)*p++))
            return 0;
    }
    return 1;
}

/* Encode Unicode codepoint `cp` as UTF-8 into `out` (returns 1..4 bytes) */
static int utf8_put(u32 cp, char *out)
{
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    out[0] = '?';
    return 1;
}

/* ---- Single-byte encodings (Windows-1252, Windows-1250, ISO-8859-2) ---- */
static const u16 cp1252_80_9f[32] = {
    0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
    0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178
};

/* Windows-1250 0x80..0xFF (Central European / Polish) */
static const u16 cp1250_80_ff[128] = {
    0x20AC,0xFFFD,0x201A,0xFFFD,0x201E,0x2026,0x2020,0x2021,0xFFFD,0x2030,0x0160,0x2039,0x015A,0x0164,0x017D,0x0179,
    0xFFFD,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0xFFFD,0x2122,0x0161,0x203A,0x015B,0x0165,0x017E,0x017A,
    0x00A0,0x02C7,0x02D8,0x0141,0x00A4,0x0104,0x00A6,0x00A7,0x00A8,0x00A9,0x015E,0x00AB,0x00AC,0x00AD,0x00AE,0x017B,
    0x00B0,0x00B1,0x02DB,0x0142,0x00B4,0x00B5,0x00B6,0x00B7,0x00B8,0x0105,0x015F,0x00BB,0x013D,0x02DD,0x013E,0x017C,
    0x0154,0x00C1,0x00C2,0x0102,0x00C4,0x0139,0x0106,0x00C7,0x010C,0x00C9,0x0118,0x00CB,0x011A,0x00CD,0x00CE,0x010E,
    0x0110,0x0143,0x0147,0x00D3,0x00D4,0x0150,0x00D6,0x00D7,0x0158,0x016E,0x00DA,0x0170,0x00DC,0x00DD,0x0162,0x00DF,
    0x0155,0x00E1,0x00E2,0x0103,0x00E4,0x013A,0x0107,0x00E7,0x010D,0x00E9,0x0119,0x00EB,0x011B,0x00ED,0x00EE,0x010F,
    0x0111,0x0144,0x0148,0x00F3,0x00F4,0x0151,0x00F6,0x00F7,0x0159,0x016F,0x00FA,0x0171,0x00FC,0x00FD,0x0163,0x02D9
};

/* ISO-8859-2 0xA0..0xFF (Central European / Polish) */
static const u16 iso8859_2_a0_ff[96] = {
    0x00A0,0x0104,0x02D8,0x0141,0x00A4,0x013D,0x015A,0x00A7,0x00A8,0x0160,0x015E,0x0164,0x0179,0x00AD,0x017D,0x017B,
    0x00B0,0x0105,0x02DB,0x0142,0x00B4,0x013E,0x015B,0x02C7,0x00B8,0x0161,0x015F,0x0165,0x017A,0x02DD,0x017E,0x017C,
    0x0154,0x00C1,0x00C2,0x0102,0x00C4,0x0139,0x0106,0x00C7,0x010C,0x00C9,0x0118,0x00CB,0x011A,0x00CD,0x00CE,0x010E,
    0x0110,0x0143,0x0147,0x00D3,0x00D4,0x0150,0x00D6,0x00D7,0x0158,0x016E,0x00DA,0x0170,0x00DC,0x00DD,0x0162,0x00DF,
    0x0155,0x00E1,0x00E2,0x0103,0x00E4,0x013A,0x0107,0x00E7,0x010D,0x00E9,0x0119,0x00EB,0x011B,0x00ED,0x00EE,0x010F,
    0x0111,0x0144,0x0148,0x00F3,0x00F4,0x0151,0x00F6,0x00F7,0x0159,0x016F,0x00FA,0x0171,0x00FC,0x00FD,0x0163,0x02D9
};

enum { ENC_UTF8 = 0, ENC_WIN1252 = 1, ENC_WIN1250 = 2, ENC_ISO8859_2 = 3 };

static int detect_encoding(const u8 *raw, u32 len, const char *http_charset)
{
    char cs[48];
    cs[0] = 0;
    if (http_charset && http_charset[0])
        dm_copy(cs, http_charset, sizeof(cs));

    /* Scan first 4 KB for <meta charset=...> if HTTP didn't specify utf-8 */
    u32 scan = len < 4096u ? len : 4096u;
    if (!cs[0]) {
        for (u32 i = 0; i + 12 < scan; i++) {
            if (dm_eq_ci_n((const char *)raw + i, "charset=", 8)) {
                u32 p = i + 8;
                if (raw[p] == '"' || raw[p] == '\'')
                    p++;
                int k = 0;
                while (p < scan && raw[p] != '"' && raw[p] != '\'' && raw[p] != ';' &&
                       raw[p] != '>' && !dm_ws(raw[p]) && k < (int)sizeof(cs) - 1)
                    cs[k++] = (char)dm_lo(raw[p++]);
                cs[k] = 0;
                break;
            }
        }
    }
    if (dm_starts_ci(cs, "utf-8") || dm_starts_ci(cs, "utf8"))
        return ENC_UTF8;
    if (dm_starts_ci(cs, "windows-1250") || dm_starts_ci(cs, "cp1250"))
        return ENC_WIN1250;
    if (dm_starts_ci(cs, "iso-8859-2") || dm_starts_ci(cs, "latin2") || dm_starts_ci(cs, "latin-2"))
        return ENC_ISO8859_2;
    if (dm_starts_ci(cs, "iso-8859-1") || dm_starts_ci(cs, "windows-1252") ||
        dm_starts_ci(cs, "latin1") || dm_starts_ci(cs, "cp1252")) {
        /* Note: Google and some servers send header ISO-8859-1 while body is valid UTF-8 or Latin-1;
           check if non-ASCII bytes are valid UTF-8 sequences first! */
        int saw_hi = 0, invalid_utf8 = 0;
        for (u32 i = 0; i < len;) {
            u8 b = raw[i];
            if (b < 0x80) { i++; continue; }
            saw_hi = 1;
            if ((b & 0xE0) == 0xC0 && i + 1 < len && (raw[i + 1] & 0xC0) == 0x80) { i += 2; continue; }
            if ((b & 0xF0) == 0xE0 && i + 2 < len && (raw[i + 1] & 0xC0) == 0x80 && (raw[i + 2] & 0xC0) == 0x80) { i += 3; continue; }
            if ((b & 0xF8) == 0xF0 && i + 3 < len && (raw[i + 1] & 0xC0) == 0x80 && (raw[i + 2] & 0xC0) == 0x80 && (raw[i + 3] & 0xC0) == 0x80) { i += 4; continue; }
            invalid_utf8 = 1;
            break;
        }
        return (!saw_hi || !invalid_utf8) ? ENC_UTF8 : ENC_WIN1252;
    }
    return ENC_UTF8;
}

static void (*g_dom_poll)(void);

void dom_set_poll(void (*fn)(void));
void dom_set_poll(void (*fn)(void))
{
    g_dom_poll = fn;
}

static const char *ensure_utf8(const u8 *raw, u32 len, int enc, u32 *out_len)
{
    if (enc == ENC_UTF8) {
        *out_len = len;
        return (const char *)raw;
    }
    char *dst = dom_xcode_buf();
    u32 o = 0;
    for (u32 i = 0; i < len && o + 5 < DOM_XCODE_CAP; i++) {
        if (g_dom_poll && (i & 0x3FFFu) == 0)
            g_dom_poll();
        u8 b = raw[i];
        if (b < 0x80u) {
            dst[o++] = (char)b;
            continue;
        }
        u32 cp = b;
        if (enc == ENC_WIN1250)
            cp = cp1250_80_ff[b - 0x80u];
        else if (enc == ENC_ISO8859_2)
            cp = b >= 0xA0u ? iso8859_2_a0_ff[b - 0xA0u] : cp1252_80_9f[b - 0x80u];
        else if (enc == ENC_WIN1252 && b < 0xA0u)
            cp = cp1252_80_9f[b - 0x80u];
        o += (u32)utf8_put(cp, dst + o);
    }
    dst[o] = 0;
    *out_len = o;
    return dst;
}

/* ---- HTML Entity Decoder ---- */
struct named_ent { const char *name; u16 cp; };
static const struct named_ent entities[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
    {"nbsp", 0x00A0}, {"shy", 0x00AD}, {"zwnj", 0x200C}, {"zwj", 0x200D},
    {"thinsp", 0x2009}, {"ensp", 0x2002}, {"emsp", 0x2003},
    {"ndash", 0x2013}, {"mdash", 0x2014}, {"minus", 0x2212},
    {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"sbquo", 0x201A},
    {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bdquo", 0x201E},
    {"laquo", 0x00AB}, {"raquo", 0x00BB}, {"lsaquo", 0x2039}, {"rsaquo", 0x203A},
    {"bull", 0x2022}, {"middot", 0x00B7}, {"hellip", 0x2026}, {"prime", '\''}, {"Prime", '"'},
    {"copy", 0x00A9}, {"reg", 0x00AE}, {"trade", 0x2122}, {"permil", 0x2030},
    {"euro", 0x20AC}, {"pound", 0x00A3}, {"yen", 0x00A5}, {"cent", 0x00A2},
    {"sect", 0x00A7}, {"para", 0x00B6}, {"deg", 0x00B0}, {"plusmn", 0x00B1},
    {"times", 0x00D7}, {"divide", 0x00F7}, {"frac12", 0x00BD}, {"frac14", 0x00BC},
    {"asymp", 0x2248}, {"ne", 0x2260}, {"le", 0x2264}, {"ge", 0x2265}, {"infin", 0x221E},
    {"rarr", 0x2192}, {"larr", 0x2190}, {"uarr", 0x2191}, {"darr", 0x2193}, {"harr", 0x2194},
    {"hearts", 0x2665}, {"starf", 0x2605}, {"check", 0x2713}, {"cross", 0x2717},
    {"oacute", 0x00F3}, {"Oacute", 0x00D3}, {"lstrok", 0x0142}, {"Lstrok", 0x0141},
    {"aogon", 0x0105}, {"Aogon", 0x0104}, {"eogon", 0x0119}, {"Eogon", 0x0118},
    {"cacute", 0x0107}, {"Cacute", 0x0106}, {"sacute", 0x015B}, {"Sacute", 0x015A},
    {"nacute", 0x0144}, {"Nacute", 0x0143}, {"zacute", 0x017A}, {"Zacute", 0x0179},
    {"zdot", 0x017C}, {"Zdot", 0x017B},
    {"eacute", 0x00E9}, {"Eacute", 0x00C9}, {"egrave", 0x00E8}, {"ecirc", 0x00EA},
    {"aacute", 0x00E1}, {"agrave", 0x00E0}, {"auml", 0x00E4}, {"Auml", 0x00C4},
    {"ouml", 0x00F6}, {"Ouml", 0x00D6}, {"uuml", 0x00FC}, {"Uuml", 0x00DC},
    {"szlig", 0x00DF}, {"ntilde", 0x00F1}, {"ccedil", 0x00E7},
    {0, 0}
};

int dom_decode_entities(const char *src, int len, char *dst, int cap)
{
    int out = 0;
    if (cap <= 0)
        return 0;
    for (int i = 0; i < len && out < cap - 5;) {
        if (src[i] != '&') {
            dst[out++] = src[i++];
            continue;
        }
        int semi = i + 1;
        while (semi < len && semi - i < 14 && src[semi] != ';' &&
               src[semi] != '&' && !dm_ws((u8)src[semi]))
            semi++;
        if (semi < len && src[semi] == ';' && semi > i + 1) {
            const char *ent = src + i + 1;
            int elen = semi - (i + 1);
            u32 cp = 0;
            int matched = 0;
            if (ent[0] == '#') {
                if (elen > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                    matched = 1;
                    for (int k = 2; k < elen; k++) {
                        int d = ent[k] >= '0' && ent[k] <= '9' ? ent[k] - '0' :
                                ent[k] >= 'a' && ent[k] <= 'f' ? ent[k] - 'a' + 10 :
                                ent[k] >= 'A' && ent[k] <= 'F' ? ent[k] - 'A' + 10 : -1;
                        if (d < 0) { matched = 0; break; }
                        cp = (cp << 4) | (u32)d;
                    }
                } else if (elen > 1) {
                    matched = 1;
                    for (int k = 1; k < elen; k++) {
                        if (ent[k] < '0' || ent[k] > '9') { matched = 0; break; }
                        cp = cp * 10u + (u32)(ent[k] - '0');
                    }
                }
                if (matched && cp >= 0x80u && cp <= 0x9Fu)
                    cp = cp1252_80_9f[cp - 0x80u];
                if (cp == 0)
                    matched = 0;
            } else {
                char c0 = (char)dm_lo((u8)ent[0]);
                if (elen == 4 && c0 == 'n' && dm_eq_ci_n(ent, "nbsp", 4)) {
                    cp = 0x00A0; matched = 1;
                } else if (elen == 3 && c0 == 'a' && dm_eq_ci_n(ent, "amp", 3)) {
                    cp = '&'; matched = 1;
                } else if (elen == 4 && c0 == 'q' && dm_eq_ci_n(ent, "quot", 4)) {
                    cp = '"'; matched = 1;
                } else if (elen == 2 && c0 == 'l' && dm_eq_ci_n(ent, "lt", 2)) {
                    cp = '<'; matched = 1;
                } else if (elen == 2 && c0 == 'g' && dm_eq_ci_n(ent, "gt", 2)) {
                    cp = '>'; matched = 1;
                } else if (elen == 4 && c0 == 'a' && dm_eq_ci_n(ent, "apos", 4)) {
                    cp = '\''; matched = 1;
                } else if (elen == 5 && c0 == 'n' && dm_eq_ci_n(ent, "ndash", 5)) {
                    cp = 0x2013; matched = 1;
                } else if (elen == 5 && c0 == 'm' && dm_eq_ci_n(ent, "mdash", 5)) {
                    cp = 0x2014; matched = 1;
                } else {
                    char ebuf[16];
                    for (int k = 0; k < elen; k++)
                        ebuf[k] = ent[k];
                    ebuf[elen] = 0;
                    for (int k = 0; entities[k].name; k++) {
                        if (dm_lo((u8)entities[k].name[0]) != c0)
                            continue;
                        if (dm_eq(ebuf, entities[k].name) || dm_eq_ci(ebuf, entities[k].name)) {
                            cp = entities[k].cp;
                            matched = 1;
                            if (dm_eq(ebuf, entities[k].name))
                                break;
                        }
                    }
                }
            }
            if (matched) {
                out += utf8_put(cp, dst + out);
                i = semi + 1;
                continue;
            }
        }
        dst[out++] = src[i++];
    }
    dst[out] = 0;
    return out;
}

/* ---- Tag Dictionary ---- */
struct tag_def { const char *name; u8 len; u8 id; u8 is_void; };
static const struct tag_def tag_defs[] = {
    {"html", 4, TAG_HTML, 0}, {"head", 4, TAG_HEAD, 0}, {"body", 4, TAG_BODY, 0},
    {"title", 5, TAG_TITLE, 0}, {"style", 5, TAG_STYLE, 0}, {"link", 4, TAG_LINK, 1},
    {"meta", 4, TAG_META, 1}, {"base", 4, TAG_BASE, 1},
    {"script", 6, TAG_SCRIPT, 0}, {"noscript", 8, TAG_NOSCRIPT, 0}, {"template", 8, TAG_TEMPLATE, 0},
    {"div", 3, TAG_DIV, 0}, {"main", 4, TAG_MAIN, 0}, {"header", 6, TAG_HEADER, 0},
    {"footer", 6, TAG_FOOTER, 0}, {"nav", 3, TAG_NAV, 0}, {"section", 7, TAG_SECTION, 0},
    {"article", 7, TAG_ARTICLE, 0}, {"aside", 5, TAG_ASIDE, 0},
    {"p", 1, TAG_P, 0}, {"h1", 2, TAG_H1, 0}, {"h2", 2, TAG_H2, 0}, {"h3", 2, TAG_H3, 0},
    {"h4", 2, TAG_H4, 0}, {"h5", 2, TAG_H5, 0}, {"h6", 2, TAG_H6, 0},
    {"ul", 2, TAG_UL, 0}, {"ol", 2, TAG_OL, 0}, {"li", 2, TAG_LI, 0},
    {"dl", 2, TAG_DL, 0}, {"dt", 2, TAG_DT, 0}, {"dd", 2, TAG_DD, 0},
    {"blockquote", 10, TAG_BLOCKQUOTE, 0}, {"pre", 3, TAG_PRE, 0}, {"code", 4, TAG_CODE, 0},
    {"kbd", 3, TAG_KBD, 0}, {"samp", 4, TAG_SAMP, 0}, {"hr", 2, TAG_HR, 1},
    {"br", 2, TAG_BR, 1}, {"wbr", 3, TAG_WBR, 1},
    {"a", 1, TAG_A, 0}, {"span", 4, TAG_SPAN, 0}, {"b", 1, TAG_B, 0}, {"strong", 6, TAG_STRONG, 0},
    {"i", 1, TAG_I, 0}, {"em", 2, TAG_EM, 0}, {"u", 1, TAG_U, 0}, {"s", 1, TAG_S, 0},
    {"strike", 6, TAG_S, 0}, {"del", 3, TAG_DEL, 0}, {"ins", 3, TAG_INS, 0},
    {"small", 5, TAG_SMALL, 0}, {"big", 3, TAG_BIG, 0}, {"sub", 3, TAG_SUB, 0}, {"sup", 3, TAG_SUP, 0},
    {"mark", 4, TAG_MARK, 0}, {"abbr", 4, TAG_ABBR, 0}, {"time", 4, TAG_TIME, 0},
    {"q", 1, TAG_Q, 0}, {"cite", 4, TAG_CITE, 0},
    {"img", 3, TAG_IMG, 1}, {"picture", 7, TAG_PICTURE, 0}, {"source", 6, TAG_SOURCE, 1},
    {"svg", 3, TAG_SVG, 0}, {"g", 1, TAG_G, 0}, {"defs", 4, TAG_DEFS, 0},
    {"symbol", 6, TAG_SYMBOL, 0}, {"mask", 4, TAG_MASK, 0},
    {"path", 4, TAG_PATH, 1}, {"rect", 4, TAG_RECT, 1}, {"circle", 6, TAG_CIRCLE, 1},
    {"ellipse", 7, TAG_ELLIPSE, 1}, {"line", 4, TAG_LINE, 1},
    {"polygon", 7, TAG_POLYGON, 1}, {"polyline", 8, TAG_POLYLINE, 1},
    {"canvas", 6, TAG_CANVAS, 0}, {"figure", 6, TAG_FIGURE, 0}, {"figcaption", 10, TAG_FIGCAPTION, 0},
    {"details", 7, TAG_DETAILS, 0}, {"summary", 7, TAG_SUMMARY, 0},
    {"table", 5, TAG_TABLE, 0}, {"thead", 5, TAG_THEAD, 0}, {"tbody", 5, TAG_TBODY, 0},
    {"tfoot", 5, TAG_TFOOT, 0}, {"tr", 2, TAG_TR, 0}, {"th", 2, TAG_TH, 0}, {"td", 2, TAG_TD, 0},
    {"caption", 7, TAG_CAPTION, 0}, {"col", 3, TAG_COL, 1}, {"colgroup", 8, TAG_COLGROUP, 0},
    {"form", 4, TAG_FORM, 0}, {"input", 5, TAG_INPUT, 1}, {"button", 6, TAG_BUTTON, 0},
    {"textarea", 8, TAG_TEXTAREA, 0}, {"select", 6, TAG_SELECT, 0},
    {"optgroup", 8, TAG_OPTGROUP, 0}, {"option", 6, TAG_OPTION, 0},
    {"label", 5, TAG_LABEL, 0}, {"fieldset", 8, TAG_FIELDSET, 0}, {"legend", 6, TAG_LEGEND, 0},
    {"center", 6, TAG_CENTER, 0}, {"font", 4, TAG_FONT, 0}, {"iframe", 6, TAG_IFRAME, 0},
    {"area", 4, TAG_UNKNOWN, 1}, {"embed", 5, TAG_UNKNOWN, 1}, {"param", 5, TAG_UNKNOWN, 1},
    {"track", 5, TAG_UNKNOWN, 1},
    {0, 0, 0, 0}
};

static const char *const k_common_attrs[28] = {
    "class", "href", "id", "title", "style", "src", "alt", "type",
    "name", "value", "width", "height", "rel", "role", "target", "media",
    "data-src", "srcset", "data-srcset", "loading", "decoding", "placeholder",
    "aria-label", "aria-hidden", "aria-expanded", "aria-controls", "colspan", "viewbox"
};
static const u8 k_common_attr_lens[28] = {
    5, 4, 2, 5, 5, 3, 3, 4,
    4, 5, 5, 6, 3, 4, 6, 5,
    8, 6, 11, 7, 8, 11,
    10, 11, 13, 13, 7, 7
};

static u8 lookup_tag_ex(const char *name, int len, int *out_void)
{
    if (out_void) *out_void = 0;
    if (len <= 0 || len > 10)
        return TAG_UNKNOWN;
    char c0 = (char)dm_lo((u8)name[0]);
    if (len == 1) {
        switch (c0) {
        case 'a': return TAG_A;
        case 'p': return TAG_P;
        case 'b': return TAG_B;
        case 'i': return TAG_I;
        case 'u': return TAG_U;
        case 's': return TAG_S;
        case 'q': return TAG_Q;
        case 'g': return TAG_G;
        default:  return TAG_UNKNOWN;
        }
    }
    char c1 = (char)dm_lo((u8)name[1]);
    if (len == 2) {
        switch (c0) {
        case 'l': return (c1 == 'i') ? TAG_LI : TAG_UNKNOWN;
        case 't': return (c1 == 'd') ? TAG_TD : (c1 == 'r') ? TAG_TR : (c1 == 'h') ? TAG_TH : TAG_UNKNOWN;
        case 'u': return (c1 == 'l') ? TAG_UL : TAG_UNKNOWN;
        case 'o': return (c1 == 'l') ? TAG_OL : TAG_UNKNOWN;
        case 'b': if (c1 == 'r') { if (out_void) *out_void = 1; return TAG_BR; } return TAG_UNKNOWN;
        case 'h':
            if (c1 == 'r') { if (out_void) *out_void = 1; return TAG_HR; }
            if (c1 >= '1' && c1 <= '6') return (u8)(TAG_H1 + (c1 - '1'));
            return TAG_UNKNOWN;
        case 'e': return (c1 == 'm') ? TAG_EM : TAG_UNKNOWN;
        case 'd': return (c1 == 'l') ? TAG_DL : (c1 == 't') ? TAG_DT : (c1 == 'd') ? TAG_DD : TAG_UNKNOWN;
        default:  return TAG_UNKNOWN;
        }
    }
    char clast = (char)dm_lo((u8)name[len - 1]);
    if (len == 3) {
        if (c0 == 'd' && c1 == 'i' && clast == 'v') return TAG_DIV;
        if (c0 == 'i' && c1 == 'm' && clast == 'g') { if (out_void) *out_void = 1; return TAG_IMG; }
        if (c0 == 's' && c1 == 'u' && clast == 'p') return TAG_SUP;
        if (c0 == 's' && c1 == 'u' && clast == 'b') return TAG_SUB;
        if (c0 == 's' && c1 == 'v' && clast == 'g') return TAG_SVG;
        if (c0 == 'n' && c1 == 'a' && clast == 'v') return TAG_NAV;
        if (c0 == 'p' && c1 == 'r' && clast == 'e') return TAG_PRE;
    } else if (len == 4) {
        if (c0 == 's' && c1 == 'p' && dm_lo((u8)name[2]) == 'a' && clast == 'n') return TAG_SPAN;
        if (c0 == 'l' && c1 == 'i' && dm_lo((u8)name[2]) == 'n' && clast == 'k') { if (out_void) *out_void = 1; return TAG_LINK; }
        if (c0 == 'm' && c1 == 'e' && dm_lo((u8)name[2]) == 't' && clast == 'a') { if (out_void) *out_void = 1; return TAG_META; }
        if (c0 == 'c' && c1 == 'o' && dm_lo((u8)name[2]) == 'd' && clast == 'e') return TAG_CODE;
        if (c0 == 'p' && c1 == 'a' && dm_lo((u8)name[2]) == 't' && clast == 'h') { if (out_void) *out_void = 1; return TAG_PATH; }
        if (c0 == 'b' && c1 == 'o' && dm_lo((u8)name[2]) == 'd' && clast == 'y') return TAG_BODY;
        if (c0 == 'h' && c1 == 'e' && dm_lo((u8)name[2]) == 'a' && clast == 'd') return TAG_HEAD;
        if (c0 == 'h' && c1 == 't' && dm_lo((u8)name[2]) == 'm' && clast == 'l') return TAG_HTML;
    }
    for (int i = 0; tag_defs[i].name; i++) {
        if ((int)tag_defs[i].len != len)
            continue;
        const char *tn = tag_defs[i].name;
        if (tn[0] != c0 || tn[len - 1] != clast || tn[1] != c1)
            continue;
        int ok = 1;
        for (int k = 2; k < len - 1; k++) {
            if (dm_lo((u8)name[k]) != tn[k]) { ok = 0; break; }
        }
        if (ok) {
            if (out_void) *out_void = tag_defs[i].is_void;
            return tag_defs[i].id;
        }
    }
    return TAG_UNKNOWN;
}

u8 dom_tag_from_name(const char *name, int len)
{
    return lookup_tag_ex(name, len, 0);
}

const char *dom_tag_name(const struct dom_doc *doc, int node_idx)
{
    if (node_idx < 0 || (u32)node_idx >= doc->node_count)
        return "";
    return dom_str(doc, doc->nodes[node_idx].name_or_text);
}

/* ---- String Pool & Tree Operations ---- */
u32 dom_intern(struct dom_doc *doc, const char *s, int len)
{
    if (!s || len <= 0)
        return 0;
    if (doc->str_used + (u32)len + 1u >= DOM_STR_POOL_CAP)
        return 0;
    u32 off = doc->str_used;
    char * restrict dst = doc->str_pool + off;
    const char * restrict src = s;
    for (int i = 0; i < len; i++)
        dst[i] = src[i];
    dst[len] = 0;
    doc->str_used = off + (u32)len + 1u;
    return off;
}

static u32 dom_intern_lower(struct dom_doc *doc, const char *s, int len)
{
    if (!s || len <= 0)
        return 0;
    if (doc->str_used + (u32)len + 1u >= DOM_STR_POOL_CAP)
        return 0;
    u32 off = doc->str_used;
    char * restrict dst = doc->str_pool + off;
    const char * restrict src = s;
    for (int i = 0; i < len; i++)
        dst[i] = (char)dm_lo((u8)src[i]);
    dst[len] = 0;
    doc->str_used = off + (u32)len + 1u;
    return off;
}

const char *dom_str(const struct dom_doc *doc, u32 off)
{
    if (off >= doc->str_used)
        return "";
    return doc->str_pool + off;
}

static int alloc_node(struct dom_doc *doc, u8 type, u8 tag)
{
    if (doc->node_count >= DOM_MAX_NODES)
        return -1;
    int idx = (int)doc->node_count++;
    struct dom_node *n = &doc->nodes[idx];
    u32 *p32 = (u32 *)n;
    for (u32 i = 0; i < sizeof(*n) / 4u; i++)
        p32[i] = 0;
    u8 *p = (u8 *)n;
    for (u32 i = (sizeof(*n) & ~3u); i < sizeof(*n); i++)
        p[i] = 0;
    n->type = type;
    n->tag = tag;
    n->parent = -1;
    n->first_child = -1;
    n->last_child = -1;
    n->prev_sib = -1;
    n->next_sib = -1;
    n->first_attr = -1;
    n->canvas_slot = -1;
    n->selected_idx = -1;
    return idx;
}

void dom_reset(struct dom_doc *doc, const char *base_url)
{
    doc->magic = DOM_MAGIC;
    doc->node_count = 0;
    doc->attr_count = 0;
    doc->str_used = 1;
    doc->str_pool[0] = 0; /* offset 0 is always "" */
    doc->dirty_gen = 1;
    doc->title[0] = 0;
    dm_copy(doc->base_url, base_url ? base_url : "", sizeof(doc->base_url));
    for (int i = 0; i < TAG_COUNT; i++)
        doc->tag_str_off[i] = 0;
    for (int i = 0; tag_defs[i].name; i++) {
        u8 tid = tag_defs[i].id;
        if (tid != TAG_UNKNOWN && tid < TAG_COUNT && !doc->tag_str_off[tid])
            doc->tag_str_off[tid] = dom_intern(doc, tag_defs[i].name, tag_defs[i].len);
    }
    for (int i = 0; i < 28; i++)
        doc->common_attr_off[i] = dom_intern(doc, k_common_attrs[i], dm_len(k_common_attrs[i]));
    doc->root = (s16)alloc_node(doc, DOM_DOCUMENT, TAG_UNKNOWN);
    doc->html_node = -1;
    doc->head_node = -1;
    doc->body_node = -1;
}

static u32 intern_attr_name_dedup(struct dom_doc *doc, const char *aname_lo, int alen)
{
    if (alen <= 0) return 0;
    if (alen >= 2 && alen <= 13) {
        char c0 = aname_lo[0];
        for (int i = 0; i < 28; i++) {
            if ((int)k_common_attr_lens[i] == alen && k_common_attrs[i][0] == c0 && dm_eq(aname_lo, k_common_attrs[i]))
                return doc->common_attr_off[i];
        }
    }
    return dom_intern(doc, aname_lo, alen);
}

int dom_create_element(struct dom_doc *doc, const char *tag_name)
{
    int len = dm_len(tag_name);
    u8 tid = dom_tag_from_name(tag_name, len);
    int idx = alloc_node(doc, DOM_ELEMENT, tid);
    if (idx < 0)
        return -1;
    doc->nodes[idx].name_or_text = dom_intern_lower(doc, tag_name, len);
    doc->nodes[idx].tag_name_len = (u16)len;
    doc->dirty_gen++;
    return idx;
}

int dom_create_text(struct dom_doc *doc, const char *text)
{
    int idx = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
    if (idx < 0)
        return -1;
    doc->nodes[idx].name_or_text = dom_intern(doc, text ? text : "", dm_len(text));
    doc->dirty_gen++;
    return idx;
}

static void unlink_node(struct dom_doc *doc, int child)
{
    struct dom_node *c = &doc->nodes[child];
    if (c->parent < 0)
        return;
    struct dom_node *p = &doc->nodes[c->parent];
    if (c->prev_sib >= 0)
        doc->nodes[c->prev_sib].next_sib = c->next_sib;
    else
        p->first_child = c->next_sib;
    if (c->next_sib >= 0)
        doc->nodes[c->next_sib].prev_sib = c->prev_sib;
    else
        p->last_child = c->prev_sib;
    c->parent = -1;
    c->prev_sib = -1;
    c->next_sib = -1;
}

void dom_append_child(struct dom_doc *doc, int parent, int child)
{
    if (parent < 0 || child <= 0 || parent == child ||
        (u32)parent >= doc->node_count || (u32)child >= doc->node_count)
        return;
    unlink_node(doc, child);
    struct dom_node *p = &doc->nodes[parent];
    struct dom_node *c = &doc->nodes[child];
    c->parent = (s16)parent;
    c->prev_sib = p->last_child;
    c->next_sib = -1;
    if (p->last_child >= 0)
        doc->nodes[p->last_child].next_sib = (s16)child;
    else
        p->first_child = (s16)child;
    p->last_child = (s16)child;
    doc->dirty_gen++;
}

void dom_insert_before(struct dom_doc *doc, int parent, int child, int ref_child)
{
    if (ref_child < 0) {
        dom_append_child(doc, parent, child);
        return;
    }
    if (parent < 0 || child <= 0 || child == ref_child ||
        (u32)parent >= doc->node_count || (u32)child >= doc->node_count ||
        (u32)ref_child >= doc->node_count || doc->nodes[ref_child].parent != parent)
        return;
    unlink_node(doc, child);
    struct dom_node *p = &doc->nodes[parent];
    struct dom_node *c = &doc->nodes[child];
    struct dom_node *r = &doc->nodes[ref_child];
    c->parent = (s16)parent;
    c->prev_sib = r->prev_sib;
    c->next_sib = (s16)ref_child;
    if (r->prev_sib >= 0)
        doc->nodes[r->prev_sib].next_sib = (s16)child;
    else
        p->first_child = (s16)child;
    r->prev_sib = (s16)child;
    doc->dirty_gen++;
}

void dom_remove_node(struct dom_doc *doc, int node)
{
    if (node <= 0 || (u32)node >= doc->node_count)
        return;
    unlink_node(doc, node);
    doc->dirty_gen++;
}

void dom_clear_children(struct dom_doc *doc, int parent)
{
    if (parent < 0 || (u32)parent >= doc->node_count)
        return;
    int cur = doc->nodes[parent].first_child;
    while (cur >= 0) {
        int nxt = doc->nodes[cur].next_sib;
        doc->nodes[cur].parent = -1;
        doc->nodes[cur].prev_sib = -1;
        doc->nodes[cur].next_sib = -1;
        cur = nxt;
    }
    doc->nodes[parent].first_child = -1;
    doc->nodes[parent].last_child = -1;
    doc->dirty_gen++;
}

/* ---- Attributes & Classes ---- */
static u32 dom_cls_tok_bloom(const char *s, int len)
{
    u32 h = 5381u;
    for (int i = 0; i < len; i++)
        h = ((h << 5) + h) ^ (u32)dm_lo((u8)s[i]);
    return (1u << (h & 31u)) | (1u << ((h >> 6) & 31u));
}

static u32 dom_cls_list_bloom(const char *list)
{
    u32 bm = 0;
    if (!list) return 0;
    const char *p = list;
    while (*p) {
        while (*p && dm_ws((u8)*p)) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !dm_ws((u8)*p)) p++;
        bm |= dom_cls_tok_bloom(s, (int)(p - s));
    }
    return bm;
}

static void sync_special_attr(struct dom_doc *doc, struct dom_node *n, const char *name, u32 val_off)
{
    if (dm_eq(name, "id"))
        n->id_off = val_off;
    else if (dm_eq(name, "class")) {
        n->class_off = val_off;
        n->cls_bloom = val_off ? dom_cls_list_bloom(dom_str(doc, val_off)) : 0;
    } else if (dm_eq(name, "style"))
        n->style_off = val_off;
    else if (dm_eq(name, "checked"))
        n->flags |= DOM_F_CHECKED;
    else if (dm_eq(name, "disabled"))
        n->flags |= DOM_F_DISABLED;
    else if (dm_eq(name, "hidden"))
        n->flags |= DOM_F_HIDDEN;
    else if (dm_eq(name, "open"))
        n->flags |= DOM_F_OPEN;
    else if (dm_eq(name, "value") && !(n->flags & DOM_F_VAL_SET))
        n->val_off = val_off;
}

const char *dom_attr_get(const struct dom_doc *doc, int node, const char *name)
{
    if (node < 0 || (u32)node >= doc->node_count || !name)
        return 0;
    const struct dom_node *n = &doc->nodes[node];
    if (n->type != DOM_ELEMENT)
        return 0;
    for (s32 a = n->first_attr; a >= 0; a = doc->attrs[a].next_attr) {
        if (dm_eq_ci(dom_str(doc, doc->attrs[a].name_off), name))
            return dom_str(doc, doc->attrs[a].val_off);
    }
    return 0;
}

int dom_attr_has(const struct dom_doc *doc, int node, const char *name)
{
    return dom_attr_get(doc, node, name) != 0;
}

void dom_attr_set(struct dom_doc *doc, int node, const char *name, const char *val)
{
    if (node < 0 || (u32)node >= doc->node_count || !name || !name[0])
        return;
    struct dom_node *n = &doc->nodes[node];
    if (n->type != DOM_ELEMENT)
        return;
    u32 voff = dom_intern(doc, val ? val : "", dm_len(val));
    for (s32 a = n->first_attr; a >= 0; a = doc->attrs[a].next_attr) {
        const char *an = dom_str(doc, doc->attrs[a].name_off);
        if (dm_eq_ci(an, name)) {
            doc->attrs[a].val_off = voff;
            sync_special_attr(doc, n, an, voff);
            doc->dirty_gen++;
            return;
        }
    }
    if (doc->attr_count >= DOM_MAX_ATTRS)
        return;
    s32 idx = (s32)doc->attr_count++;
    char alo[64];
    int nlen = dm_len(name);
    u32 noff;
    if (nlen > 0 && nlen < (int)sizeof(alo)) {
        for (int k = 0; k < nlen; k++) alo[k] = (char)dm_lo((u8)name[k]);
        alo[nlen] = 0;
        noff = intern_attr_name_dedup(doc, alo, nlen);
    } else {
        noff = dom_intern_lower(doc, name, nlen);
    }
    doc->attrs[idx].name_off = noff;
    doc->attrs[idx].val_off = voff;
    doc->attrs[idx].next_attr = -1;
    if (n->first_attr < 0) {
        n->first_attr = idx;
    } else {
        s32 tail = n->first_attr;
        while (doc->attrs[tail].next_attr >= 0)
            tail = doc->attrs[tail].next_attr;
        doc->attrs[tail].next_attr = idx;
    }
    sync_special_attr(doc, n, dom_str(doc, noff), voff);
    doc->dirty_gen++;
}

void dom_attr_remove(struct dom_doc *doc, int node, const char *name)
{
    if (node < 0 || (u32)node >= doc->node_count || !name)
        return;
    struct dom_node *n = &doc->nodes[node];
    s32 prev = -1;
    for (s32 a = n->first_attr; a >= 0; a = doc->attrs[a].next_attr) {
        const char *an = dom_str(doc, doc->attrs[a].name_off);
        if (dm_eq_ci(an, name)) {
            if (prev >= 0)
                doc->attrs[prev].next_attr = doc->attrs[a].next_attr;
            else
                n->first_attr = doc->attrs[a].next_attr;
            if (dm_eq_ci(name, "id")) n->id_off = 0;
            else if (dm_eq_ci(name, "class")) { n->class_off = 0; n->cls_bloom = 0; }
            else if (dm_eq_ci(name, "style")) n->style_off = 0;
            else if (dm_eq_ci(name, "hidden")) n->flags &= (u8)~DOM_F_HIDDEN;
            else if (dm_eq_ci(name, "disabled")) n->flags &= (u8)~DOM_F_DISABLED;
            else if (dm_eq_ci(name, "checked")) n->flags &= (u8)~DOM_F_CHECKED;
            doc->dirty_gen++;
            return;
        }
        prev = a;
    }
}

static int token_in_ws_list(const char *list, const char *tok, int tok_len)
{
    if (!list || !tok_len)
        return 0;
    const char *p = list;
    while (*p) {
        while (*p && dm_ws((u8)*p)) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !dm_ws((u8)*p)) p++;
        if ((int)(p - s) == tok_len) {
            int ok = 1;
            for (int i = 0; i < tok_len; i++)
                if (s[i] != tok[i]) { ok = 0; break; }
            if (ok)
                return 1;
        }
    }
    return 0;
}

int dom_class_has(const struct dom_doc *doc, int node, const char *cls)
{
    if (node < 0 || (u32)node >= doc->node_count || !cls || !cls[0])
        return 0;
    const struct dom_node *n = &doc->nodes[node];
    if (!n->class_off)
        return 0;
    int clen = dm_len(cls);
    u32 cb = dom_cls_tok_bloom(cls, clen);
    if ((n->cls_bloom & cb) != cb)
        return 0;
    return token_in_ws_list(dom_str(doc, n->class_off), cls, clen);
}

void dom_class_add(struct dom_doc *doc, int node, const char *cls)
{
    if (!cls || !cls[0] || dom_class_has(doc, node, cls))
        return;
    const char *cur = dom_str(doc, doc->nodes[node].class_off);
    char buf[512];
    int at = 0;
    if (cur[0]) {
        for (; cur[at] && at < (int)sizeof(buf) - 2; at++)
            buf[at] = cur[at];
        buf[at++] = ' ';
    }
    for (int i = 0; cls[i] && at < (int)sizeof(buf) - 1; i++)
        buf[at++] = cls[i];
    buf[at] = 0;
    dom_attr_set(doc, node, "class", buf);
}

void dom_class_remove(struct dom_doc *doc, int node, const char *cls)
{
    if (!cls || !cls[0] || !dom_class_has(doc, node, cls))
        return;
    const char *cur = dom_str(doc, doc->nodes[node].class_off);
    int clen = dm_len(cls);
    char buf[512];
    int at = 0;
    const char *p = cur;
    while (*p) {
        while (*p && dm_ws((u8)*p)) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !dm_ws((u8)*p)) p++;
        int n = (int)(p - s);
        int match = (n == clen);
        for (int i = 0; match && i < n; i++)
            if (s[i] != cls[i]) match = 0;
        if (!match) {
            if (at > 0 && at < (int)sizeof(buf) - 1)
                buf[at++] = ' ';
            for (int i = 0; i < n && at < (int)sizeof(buf) - 1; i++)
                buf[at++] = s[i];
        }
    }
    buf[at] = 0;
    dom_attr_set(doc, node, "class", buf);
}

int dom_class_toggle(struct dom_doc *doc, int node, const char *cls)
{
    if (dom_class_has(doc, node, cls)) {
        dom_class_remove(doc, node, cls);
        return 0;
    }
    dom_class_add(doc, node, cls);
    return 1;
}

static void collect_text(const struct dom_doc *doc, int node, char *out, int *at, int cap)
{
    if (node < 0 || (u32)node >= doc->node_count || *at >= cap - 1)
        return;
    const struct dom_node *n = &doc->nodes[node];
    if (n->type == DOM_TEXT) {
        const char *s = dom_str(doc, n->name_or_text);
        while (*s && *at < cap - 1)
            out[(*at)++] = *s++;
        return;
    }
    if (n->type == DOM_ELEMENT) {
        if (n->tag == TAG_BR && *at < cap - 1) {
            out[(*at)++] = '\n';
            return;
        }
        for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib)
            collect_text(doc, c, out, at, cap);
    }
}

int dom_get_text_content(const struct dom_doc *doc, int node, char *out, int cap)
{
    int at = 0;
    if (cap <= 0)
        return 0;
    collect_text(doc, node, out, &at, cap);
    out[at] = 0;
    return at;
}

void dom_set_text_content(struct dom_doc *doc, int node, const char *text)
{
    if (node < 0 || (u32)node >= doc->node_count)
        return;
    if (doc->nodes[node].type == DOM_TEXT) {
        doc->nodes[node].name_or_text = dom_intern(doc, text ? text : "", dm_len(text));
        doc->dirty_gen++;
        return;
    }
    dom_clear_children(doc, node);
    if (text && text[0]) {
        int tn = dom_create_text(doc, text);
        if (tn > 0)
            dom_append_child(doc, node, tn);
    }
    if (doc->nodes[node].tag == TAG_TITLE)
        dm_copy(doc->title, text ? text : "", sizeof(doc->title));
}

const char *dom_input_value(const struct dom_doc *doc, int node)
{
    if (node < 0 || (u32)node >= doc->node_count)
        return "";
    const struct dom_node *n = &doc->nodes[node];
    if (n->flags & DOM_F_VAL_SET)
        return dom_str(doc, n->val_off);
    if (n->val_off)
        return dom_str(doc, n->val_off);
    if (n->tag == TAG_TEXTAREA) {
        for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib)
            if (doc->nodes[c].type == DOM_TEXT)
                return dom_str(doc, doc->nodes[c].name_or_text);
    }
    return "";
}

void dom_set_input_value(struct dom_doc *doc, int node, const char *val)
{
    if (node < 0 || (u32)node >= doc->node_count)
        return;
    doc->nodes[node].val_off = dom_intern(doc, val ? val : "", dm_len(val));
    doc->nodes[node].flags |= DOM_F_VAL_SET;
    doc->dirty_gen++;
}

/* ---- HTML5-Style Forgiving Tokenizer & Tree Builder ---- */
static int is_p_closing_block(u8 tag)
{
    switch (tag) {
    case TAG_DIV: case TAG_MAIN: case TAG_HEADER: case TAG_FOOTER: case TAG_NAV:
    case TAG_SECTION: case TAG_ARTICLE: case TAG_ASIDE: case TAG_P:
    case TAG_H1: case TAG_H2: case TAG_H3: case TAG_H4: case TAG_H5: case TAG_H6:
    case TAG_UL: case TAG_OL: case TAG_DL: case TAG_BLOCKQUOTE: case TAG_PRE:
    case TAG_HR: case TAG_TABLE: case TAG_FORM: case TAG_FIELDSET:
    case TAG_FIGURE: case TAG_DETAILS:
        return 1;
    default:
        return 0;
    }
}

static void parse_fragment_into(struct dom_doc *doc, int root_parent, const char *s, int slen, int full_doc)
{
    s16 stack[128];
    int sp = 0;
    stack[sp++] = (s16)root_parent;

    char dec_buf[4096];
    int i = 0, step_cnt = 0;
    while (i < slen && doc->node_count < DOM_MAX_NODES - 4) {
#ifndef WEB_HOST
        if (((++step_cnt) & 63) == 0) {
            if (g_dom_poll) g_dom_poll();
            else (void)now_ms();
        }
#else
        (void)step_cnt;
#endif
        if (s[i] != '<') {
            int start = i;
            while (i < slen && s[i] != '<')
                i++;
            int cur_parent = stack[sp - 1];
            /* Fast path when text slice contains no '&' character reference */
            int has_amp = 0;
            for (int k = start; k < i; k++) {
                if (s[k] == '&') { has_amp = 1; break; }
            }
            if (!has_amp) {
                int rlen = i - start;
                u8 ptag = doc->nodes[cur_parent].tag;
                int only_ws = 1;
                for (int k = start; k < i; k++)
                    if (!dm_ws((u8)s[k])) { only_ws = 0; break; }
                if (!only_ws || !(doc->nodes[cur_parent].type == DOM_DOCUMENT ||
                                  ptag == TAG_HTML || ptag == TAG_HEAD ||
                                  ptag == TAG_TABLE || ptag == TAG_THEAD ||
                                  ptag == TAG_TBODY || ptag == TAG_TR ||
                                  ptag == TAG_UL || ptag == TAG_OL || ptag == TAG_SELECT)) {
                    int tn = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
                    if (tn > 0) {
                        doc->nodes[tn].name_or_text = dom_intern(doc, s + start, rlen);
                        dom_append_child(doc, cur_parent, tn);
                    }
                }
                continue;
            }
            /* Decode entities in chunks if longer than dec_buf */
            int pos = start;
            while (pos < i) {
                int chunk = i - pos;
                if (chunk > (int)sizeof(dec_buf) - 64) {
                    chunk = (int)sizeof(dec_buf) - 64;
                    /* Don't split in the middle of an &entity; or UTF-8 sequence */
                    while (chunk > 64 && s[pos + chunk] != ' ' && s[pos + chunk] != '\n')
                        chunk--;
                }
                int dlen = dom_decode_entities(s + pos, chunk, dec_buf, sizeof(dec_buf));
                if (dlen > 0) {
                    /* Skip pure-whitespace text nodes directly under document/html/head/table/tr/ul/ol */
                    u8 ptag = doc->nodes[cur_parent].tag;
                    int only_ws = 1;
                    for (int k = 0; k < dlen; k++)
                        if (!dm_ws((u8)dec_buf[k])) { only_ws = 0; break; }
                    if (!only_ws || !(doc->nodes[cur_parent].type == DOM_DOCUMENT ||
                                      ptag == TAG_HTML || ptag == TAG_HEAD ||
                                      ptag == TAG_TABLE || ptag == TAG_THEAD ||
                                      ptag == TAG_TBODY || ptag == TAG_TR ||
                                      ptag == TAG_UL || ptag == TAG_OL || ptag == TAG_SELECT)) {
                        int tn = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
                        if (tn > 0) {
                            doc->nodes[tn].name_or_text = dom_intern(doc, dec_buf, dlen);
                            dom_append_child(doc, cur_parent, tn);
                        }
                    }
                }
                pos += chunk;
            }
            continue;
        }

        /* HTML comment <!-- ... --> */
        if (i + 3 < slen && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
            i += 4;
            while (i + 2 < slen && !(s[i] == '-' && s[i + 1] == '-' && s[i + 2] == '>'))
                i++;
            i = (i + 2 < slen) ? i + 3 : slen;
            continue;
        }
        /* <![CDATA[ ... ]]> */
        if (i + 8 < slen && dm_eq_ci_n(s + i, "<![CDATA[", 9)) {
            i += 9;
            int start = i;
            while (i + 2 < slen && !(s[i] == ']' && s[i + 1] == ']' && s[i + 2] == '>'))
                i++;
            int tn = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
            if (tn > 0 && i > start) {
                doc->nodes[tn].name_or_text = dom_intern(doc, s + start, i - start);
                dom_append_child(doc, stack[sp - 1], tn);
            }
            i = (i + 2 < slen) ? i + 3 : slen;
            continue;
        }
        /* <!DOCTYPE ...> or processing instruction <? ... > */
        if (i + 1 < slen && (s[i + 1] == '!' || s[i + 1] == '?')) {
            i += 2;
            while (i < slen && s[i] != '>')
                i++;
            if (i < slen) i++;
            continue;
        }

        /* End tag </name> */
        if (i + 2 < slen && s[i + 1] == '/') {
            i += 2;
            int nstart = i;
            while (i < slen && !dm_ws((u8)s[i]) && s[i] != '>' && s[i] != '/')
                i++;
            int nlen = i - nstart;
            while (i < slen && s[i] != '>')
                i++;
            if (i < slen) i++;
            if (nlen <= 0)
                continue;
            u8 ctag = dom_tag_from_name(s + nstart, nlen);
            /* Search open stack down to root_parent + 1 */
            int match = -1;
            for (int k = sp - 1; k >= 1; k--) {
                const struct dom_node *sn = &doc->nodes[stack[k]];
                if ((ctag != TAG_UNKNOWN && sn->tag == ctag) ||
                    (ctag == TAG_UNKNOWN && (int)sn->tag_name_len == nlen &&
                     dm_eq_ci_n(dom_str(doc, sn->name_or_text), s + nstart, nlen))) {
                    match = k;
                    break;
                }
                /* Table / document scoping boundaries */
                if ((sn->tag == TAG_TABLE && ctag != TAG_TABLE) || sn->tag == TAG_BODY || sn->tag == TAG_HTML)
                    break;
            }
            if (match >= 1)
                sp = match;
            continue;
        }

        /* Start tag <name ...> (or stray '<' in text like "2 < 5") */
        if (i + 1 >= slen || !((s[i + 1] >= 'A' && s[i + 1] <= 'Z') ||
                               (s[i + 1] >= 'a' && s[i + 1] <= 'z'))) {
            int tn = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
            if (tn > 0) {
                doc->nodes[tn].name_or_text = dom_intern(doc, "<", 1);
                dom_append_child(doc, stack[sp - 1], tn);
            }
            i++;
            continue;
        }

        i++; /* skip '<' */
        int nstart = i;
        while (i < slen && !dm_ws((u8)s[i]) && s[i] != '>' && s[i] != '/')
            i++;
        int nlen = i - nstart;
        int is_void = 0;
        u8 tag = lookup_tag_ex(s + nstart, nlen, &is_void);

        /* Implicit tag closures per HTML5 rules */
        if (is_p_closing_block(tag)) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_P) { sp = k; break; }
                if (st == TAG_TABLE || st == TAG_TD || st == TAG_TH || st == TAG_BODY) break;
            }
        }
        if (tag == TAG_LI) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_LI) { sp = k; break; }
                if (st == TAG_UL || st == TAG_OL || st == TAG_DIV || st == TAG_NAV) break;
            }
        } else if (tag == TAG_DT || tag == TAG_DD) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_DT || st == TAG_DD) { sp = k; break; }
                if (st == TAG_DL) break;
            }
        } else if (tag == TAG_TR) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_TR || st == TAG_TD || st == TAG_TH) sp = k;
                if (st == TAG_TABLE || st == TAG_THEAD || st == TAG_TBODY || st == TAG_TFOOT) break;
            }
        } else if (tag == TAG_TD || tag == TAG_TH) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_TD || st == TAG_TH) { sp = k; break; }
                if (st == TAG_TR || st == TAG_TABLE) break;
            }
        } else if (tag == TAG_THEAD || tag == TAG_TBODY || tag == TAG_TFOOT) {
            for (int k = sp - 1; k >= 1; k--) {
                u8 st = doc->nodes[stack[k]].tag;
                if (st == TAG_THEAD || st == TAG_TBODY || st == TAG_TFOOT || st == TAG_TR || st == TAG_TD || st == TAG_TH)
                    sp = k;
                if (st == TAG_TABLE) break;
            }
        } else if (tag == TAG_OPTION) {
            if (sp > 1 && doc->nodes[stack[sp - 1]].tag == TAG_OPTION)
                sp--;
        } else if (tag == TAG_BODY && sp > 1 && doc->nodes[stack[sp - 1]].tag == TAG_HEAD) {
            sp--;
        }

        int el = alloc_node(doc, DOM_ELEMENT, tag);
        if (el < 0)
            break;
        doc->nodes[el].name_or_text = (tag != TAG_UNKNOWN && tag < TAG_COUNT && doc->tag_str_off[tag] &&
                                       !(tag == TAG_S && nlen == 6))
                                      ? doc->tag_str_off[tag]
                                      : dom_intern_lower(doc, s + nstart, nlen);
        doc->nodes[el].tag_name_len = (u16)nlen;

        /* Parse attributes up to '>' (tracking tail pointer for O(1) append) */
        int self_close = 0;
        s32 attr_tail = -1;
        while (i < slen) {
            while (i < slen && dm_ws((u8)s[i]))
                i++;
            if (i >= slen)
                break;
            if (s[i] == '>') {
                i++;
                break;
            }
            if (s[i] == '/' && i + 1 < slen && s[i + 1] == '>') {
                self_close = 1;
                i += 2;
                break;
            }
            if (s[i] == '/') {
                i++;
                continue;
            }
            int astart = i;
            while (i < slen && !dm_ws((u8)s[i]) && s[i] != '=' && s[i] != '>' && s[i] != '/')
                i++;
            int alen = i - astart;
            if (alen <= 0) {
                i++;
                continue;
            }
            char aname[64];
            int ak = alen < (int)sizeof(aname) - 1 ? alen : (int)sizeof(aname) - 1;
            for (int k = 0; k < ak; k++)
                aname[k] = (char)dm_lo((u8)s[astart + k]);
            aname[ak] = 0;

            while (i < slen && dm_ws((u8)s[i]))
                i++;
            const char *vstart = "";
            int vlen = 0;
            if (i < slen && s[i] == '=') {
                i++;
                while (i < slen && dm_ws((u8)s[i]))
                    i++;
                if (i < slen && (s[i] == '"' || s[i] == '\'')) {
                    char q = s[i++];
                    vstart = s + i;
                    while (i < slen && s[i] != q)
                        i++;
                    vlen = (int)((s + i) - vstart);
                    if (i < slen && s[i] == q)
                        i++;
                } else {
                    vstart = s + i;
                    while (i < slen && !dm_ws((u8)s[i]) && s[i] != '>')
                        i++;
                    vlen = (int)((s + i) - vstart);
                }
            }
            if (doc->attr_count < DOM_MAX_ATTRS) {
                /* Skip duplicate attribute on same element per HTML5 rule (first attribute wins!) */
                int dup = 0;
                for (s32 pa = doc->nodes[el].first_attr; pa >= 0; pa = doc->attrs[pa].next_attr) {
                    if (dm_eq(dom_str(doc, doc->attrs[pa].name_off), aname)) { dup = 1; break; }
                }
                if (!dup) {
                    int has_amp = 0;
                    for (int k = 0; k < vlen; k++) {
                        if (vstart[k] == '&') { has_amp = 1; break; }
                    }
                    u32 voff;
                    if (!has_amp) {
                        voff = vlen > 0 ? dom_intern(doc, vstart, vlen) : 0;
                    } else {
                        int dlen = dom_decode_entities(vstart, vlen, dec_buf, sizeof(dec_buf));
                        voff = dlen > 0 ? dom_intern(doc, dec_buf, dlen) : 0;
                    }
                    u32 noff = intern_attr_name_dedup(doc, aname, ak);
                    s32 aidx = (s32)doc->attr_count++;
                    doc->attrs[aidx].name_off = noff;
                    doc->attrs[aidx].val_off = voff;
                    doc->attrs[aidx].next_attr = -1;
                    if (attr_tail < 0)
                        doc->nodes[el].first_attr = aidx;
                    else
                        doc->attrs[attr_tail].next_attr = aidx;
                    attr_tail = aidx;
                    sync_special_attr(doc, &doc->nodes[el], aname, voff);
                }
            }
        }

        dom_append_child(doc, stack[sp - 1], el);
        if (full_doc) {
            if (tag == TAG_HTML && doc->html_node < 0) doc->html_node = (s16)el;
            else if (tag == TAG_HEAD && doc->head_node < 0) doc->head_node = (s16)el;
            else if (tag == TAG_BODY && doc->body_node < 0) doc->body_node = (s16)el;
            else if (tag == TAG_BASE) {
                const char *bh = dom_attr_get(doc, el, "href");
                if (bh && bh[0]) {
                    char resolved[WEB_URL_MAX];
                    if (web_url_resolve(doc->base_url, bh, resolved, sizeof(resolved)))
                        dm_copy(doc->base_url, resolved, sizeof(doc->base_url));
                }
            }
        }

        /* Raw text elements: <script>, <style>, <title>, <textarea> */
        if (!self_close && (tag == TAG_SCRIPT || tag == TAG_STYLE || tag == TAG_TITLE || tag == TAG_TEXTAREA)) {
            int rstart = i;
            while (i < slen) {
                if (g_dom_poll && ((i - rstart) & 0x3FFFu) == 0x3FFFu)
                    g_dom_poll();
                if (s[i] == '<' && i + 2 + nlen <= slen && s[i + 1] == '/' &&
                    dm_eq_ci_n(s + i + 2, s + nstart, nlen) &&
                    (i + 2 + nlen == slen || dm_ws((u8)s[i + 2 + nlen]) ||
                     s[i + 2 + nlen] == '>' || s[i + 2 + nlen] == '/'))
                    break;
                i++;
            }
            int rlen = i - rstart;
            int skip_blob = 0;
            if (tag == TAG_SCRIPT) {
                const char *stp = dom_attr_get(doc, el, "type");
                if (stp && stp[0] &&
                    !dm_eq_ci(stp, "text/javascript") &&
                    !dm_eq_ci(stp, "application/javascript") &&
                    !dm_eq_ci(stp, "module")) {
                    skip_blob = 1; /* Skip huge JSON/hydration blobs to preserve str_pool */
                }
            }
            if (rlen > 0 && !skip_blob) {
                int tn = alloc_node(doc, DOM_TEXT, TAG_UNKNOWN);
                if (tn > 0) {
                    if (tag == TAG_TITLE || tag == TAG_TEXTAREA) {
                        int dlen = dom_decode_entities(s + rstart,
                                                       rlen < (int)sizeof(dec_buf) - 16 ? rlen : (int)sizeof(dec_buf) - 16,
                                                       dec_buf, sizeof(dec_buf));
                        doc->nodes[tn].name_or_text = dom_intern(doc, dec_buf, dlen);
                        if (tag == TAG_TITLE && full_doc && !doc->title[0]) {
                            /* Collapse whitespace in document title */
                            int tk = 0, spc = 0;
                            for (int k = 0; k < dlen && tk < (int)sizeof(doc->title) - 1; k++) {
                                if (dm_ws((u8)dec_buf[k])) {
                                    if (tk > 0) spc = 1;
                                } else {
                                    if (spc && tk < (int)sizeof(doc->title) - 2) { doc->title[tk++] = ' '; spc = 0; }
                                    doc->title[tk++] = dec_buf[k];
                                }
                            }
                            doc->title[tk] = 0;
                        }
                    } else {
                        doc->nodes[tn].name_or_text = dom_intern(doc, s + rstart, rlen);
                    }
                    dom_append_child(doc, el, tn);
                }
            }
            while (i < slen && s[i] != '>')
                i++;
            if (i < slen) i++;
            continue;
        }

        if (!is_void && !self_close && sp < (int)(sizeof(stack) / sizeof(stack[0])) - 1)
            stack[sp++] = (s16)el;
    }
}

static int is_head_only_tag(u8 tag)
{
    return tag == TAG_META || tag == TAG_TITLE || tag == TAG_LINK ||
           tag == TAG_STYLE || tag == TAG_BASE;
}

void dom_parse_html(struct dom_doc *doc, const u8 *raw, u32 len, const char *http_charset)
{
    int enc = detect_encoding(raw, len, http_charset);
    u32 ulen = 0;
    const char *utf8 = ensure_utf8(raw, len, enc, &ulen);
    parse_fragment_into(doc, doc->root, utf8, (int)ulen, 1);

    /* Discover existing <html>, <head>, <body> if present */
    for (int c = doc->nodes[doc->root].first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].type == DOM_ELEMENT && doc->nodes[c].tag == TAG_HTML) {
            doc->html_node = (s16)c;
            for (int hc = doc->nodes[c].first_child; hc >= 0; hc = doc->nodes[hc].next_sib) {
                if (doc->nodes[hc].type != DOM_ELEMENT) continue;
                if (doc->nodes[hc].tag == TAG_HEAD && doc->head_node < 0) doc->head_node = (s16)hc;
                if (doc->nodes[hc].tag == TAG_BODY && doc->body_node < 0) doc->body_node = (s16)hc;
            }
            break;
        }
    }

    /* HTML5 optional-tag synthesis: ensure <html>, <head>, and <body> always exist so
       :root, html, and body CSS rules match on minimal HTML5 articles without explicit tags */
    if (doc->html_node < 0 && doc->node_count + 4 < DOM_MAX_NODES) {
        int hn = dom_create_element(doc, "html");
        int hdn = dom_create_element(doc, "head");
        int bn = dom_create_element(doc, "body");
        if (hn > 0 && hdn > 0 && bn > 0) {
            int cur = doc->nodes[doc->root].first_child;
            while (cur >= 0) {
                int nxt = doc->nodes[cur].next_sib;
                if (cur != hn && cur != hdn && cur != bn) {
                    int to_head = (doc->nodes[cur].type == DOM_ELEMENT && is_head_only_tag(doc->nodes[cur].tag));
                    dom_append_child(doc, to_head ? hdn : bn, cur);
                }
                cur = nxt;
            }
            dom_append_child(doc, doc->root, hn);
            dom_append_child(doc, hn, hdn);
            dom_append_child(doc, hn, bn);
            doc->html_node = (s16)hn;
            doc->head_node = (s16)hdn;
            doc->body_node = (s16)bn;
        }
    } else if (doc->html_node > 0 && doc->body_node < 0 && doc->node_count + 2 < DOM_MAX_NODES) {
        int bn = dom_create_element(doc, "body");
        if (bn > 0) {
            int cur = doc->nodes[doc->html_node].first_child;
            while (cur >= 0) {
                int nxt = doc->nodes[cur].next_sib;
                if (cur != bn && cur != doc->head_node &&
                    !(doc->nodes[cur].type == DOM_ELEMENT && is_head_only_tag(doc->nodes[cur].tag))) {
                    dom_append_child(doc, bn, cur);
                }
                cur = nxt;
            }
            dom_append_child(doc, doc->html_node, bn);
            doc->body_node = (s16)bn;
        }
    }
    if (doc->body_node < 0)
        doc->body_node = doc->html_node >= 0 ? doc->html_node : doc->root;
    doc->dirty_gen++;
}

void dom_set_inner_html(struct dom_doc *doc, int parent_idx, const char *html_utf8)
{
    if (parent_idx < 0 || (u32)parent_idx >= doc->node_count)
        return;
    dom_clear_children(doc, parent_idx);
    if (html_utf8 && html_utf8[0])
        parse_fragment_into(doc, parent_idx, html_utf8, dm_len(html_utf8), 0);
    doc->dirty_gen++;
}

/* ---- CSS Selector Matching (compound, descendant, '>', '[attr]', ':pseudo', lists) ---- */
static int is_ident_ch(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || (u8)c >= 0x80u;
}

static int parse_css_ident_unesc(const char *s, int len, int *pos, char *out, int cap)
{
    int i = *pos, o = 0;
    while (i < len) {
        if (s[i] == '\\' && i + 1 < len) {
            i++;
            if (o + 1 < cap) out[o++] = s[i];
            i++;
        } else if (is_ident_ch((u8)s[i])) {
            if (o + 1 < cap) out[o++] = s[i];
            i++;
        } else {
            break;
        }
    }
    out[o] = 0;
    *pos = i;
    return o;
}

static int match_selector_list_slice(const struct dom_doc *doc, int node, const char *s, int len, int depth);

/* Match a single compound selector `s[0..len)` (e.g. `div.card#top[data-x="1"]:hover`) against `node` */
static int match_compound_d(const struct dom_doc *doc, int node, const char *s, int len, int depth)
{
    if (depth > 6 || node <= 0 || (u32)node >= doc->node_count)
        return 0;
    const struct dom_node *n = &doc->nodes[node];
    if (n->type != DOM_ELEMENT)
        return 0;

    int i = 0;
    while (i < len && dm_ws((u8)s[i])) i++;
    while (len > i && dm_ws((u8)s[len - 1])) len--;
    if (i >= len)
        return 0;

    /* Optional leading '*' or tag name (zero-copy fast path when unescaped) */
    if (s[i] == '*') {
        i++;
    } else if (is_ident_ch((u8)s[i]) || s[i] == '\\') {
        int ts = i, has_esc = 0;
        while (i < len) {
            if (s[i] == '\\' && i + 1 < len) { has_esc = 1; i += 2; }
            else if (is_ident_ch((u8)s[i])) i++;
            else break;
        }
        char tbuf[64];
        const char *tp = s + ts;
        int tlen = i - ts;
        if (has_esc) {
            int p = ts;
            tlen = parse_css_ident_unesc(s, len, &p, tbuf, sizeof(tbuf));
            tp = tbuf;
        }
        u8 tid = dom_tag_from_name(tp, tlen);
        if (tid != TAG_UNKNOWN) {
            if (n->tag != tid)
                return 0;
        } else {
            if ((int)n->tag_name_len != tlen || !dm_eq_ci_n(dom_str(doc, n->name_or_text), tp, tlen))
                return 0;
        }
    }

    while (i < len) {
        char ch = s[i];
        if (ch == '#') {
            i++;
            int is_pos = i, has_esc = 0;
            while (i < len) {
                if (s[i] == '\\' && i + 1 < len) { has_esc = 1; i += 2; }
                else if (is_ident_ch((u8)s[i])) i++;
                else break;
            }
            if (!n->id_off)
                return 0;
            char ibuf[96];
            const char *ip = s + is_pos;
            int ilen = i - is_pos;
            if (has_esc) {
                int p = is_pos;
                ilen = parse_css_ident_unesc(s, len, &p, ibuf, sizeof(ibuf));
                ip = ibuf;
            }
            const char *id = dom_str(doc, n->id_off);
            for (int k = 0; k < ilen; k++) {
                if (id[k] != ip[k])
                    return 0;
            }
            if (id[ilen] != 0)
                return 0;
        } else if (ch == '.') {
            i++;
            int cs_pos = i, has_esc = 0;
            while (i < len) {
                if (s[i] == '\\' && i + 1 < len) { has_esc = 1; i += 2; }
                else if (is_ident_ch((u8)s[i])) i++;
                else break;
            }
            if (!n->class_off)
                return 0;
            char cbuf[128];
            const char *cp = s + cs_pos;
            int clen = i - cs_pos;
            if (has_esc) {
                int p = cs_pos;
                clen = parse_css_ident_unesc(s, len, &p, cbuf, sizeof(cbuf));
                cp = cbuf;
            }
            u32 cb = dom_cls_tok_bloom(cp, clen);
            if ((n->cls_bloom & cb) != cb)
                return 0;
            if (!token_in_ws_list(dom_str(doc, n->class_off), cp, clen))
                return 0;
        } else if (ch == '[') {
            i++;
            while (i < len && dm_ws((u8)s[i])) i++;
            int astart = i;
            while (i < len && (is_ident_ch((u8)s[i]) || s[i] == ':')) i++;
            int alen = i - astart;
            char aname[48];
            int ak = alen < (int)sizeof(aname) - 1 ? alen : (int)sizeof(aname) - 1;
            for (int k = 0; k < ak; k++) aname[k] = (char)dm_lo((u8)s[astart + k]);
            aname[ak] = 0;
            while (i < len && dm_ws((u8)s[i])) i++;
            const char *aval = dom_attr_get(doc, node, aname);
            if (i < len && s[i] == ']') {
                i++;
                if (!aval)
                    return 0;
            } else {
                char op = s[i];
                if (op == '^' || op == '$' || op == '*' || op == '~' || op == '|') {
                    i++;
                    if (i < len && s[i] == '=') i++;
                } else if (op == '=') {
                    i++;
                }
                while (i < len && dm_ws((u8)s[i])) i++;
                char q = (i < len && (s[i] == '"' || s[i] == '\'')) ? s[i++] : 0;
                int vstart = i;
                while (i < len && ((q && s[i] != q) || (!q && s[i] != ']' && !dm_ws((u8)s[i]))))
                    i++;
                int vlen = i - vstart;
                if (q && i < len && s[i] == q) i++;
                while (i < len && s[i] != ']') i++;
                if (i < len && s[i] == ']') i++;
                if (!aval)
                    return 0;
                int avlen = dm_len(aval);
                if (op == '=') {
                    if (avlen != vlen || (vlen > 0 && !dm_eq_ci_n(aval, s + vstart, vlen)))
                        return 0;
                } else if (op == '^') {
                    if (avlen < vlen || (vlen > 0 && !dm_eq_ci_n(aval, s + vstart, vlen)))
                        return 0;
                } else if (op == '$') {
                    if (avlen < vlen || (vlen > 0 && !dm_eq_ci_n(aval + avlen - vlen, s + vstart, vlen)))
                        return 0;
                } else if (op == '~') {
                    if (!token_in_ws_list(aval, s + vstart, vlen))
                        return 0;
                } else if (op == '|') {
                    if (avlen < vlen || !dm_eq_ci_n(aval, s + vstart, vlen) ||
                        (avlen > vlen && aval[vlen] != '-'))
                        return 0;
                } else if (op == '*') {
                    int found = 0;
                    for (int p = 0; p + vlen <= avlen; p++)
                        if (dm_eq_ci_n(aval + p, s + vstart, vlen)) { found = 1; break; }
                    if (!found)
                        return 0;
                }
            }
        } else if (ch == ':') {
            i++;
            if (i < len && s[i] == ':') {
                /* Pseudo-elements (::before, ::after, etc.) do not match element boxes directly */
                return 0;
            }
            int pstart = i;
            while (i < len && is_ident_ch((u8)s[i]))
                i++;
            int plen = i - pstart;
            int arg_start = 0, arg_len = 0;
            if (i < len && s[i] == '(') {
                i++;
                arg_start = i;
                int depth_p = 1;
                while (i < len && depth_p > 0) {
                    if (s[i] == '\\' && i + 1 < len) { i += 2; continue; }
                    if (s[i] == '(') depth_p++;
                    else if (s[i] == ')') depth_p--;
                    if (depth_p > 0) i++;
                }
                arg_len = i - arg_start;
                if (i < len && s[i] == ')') i++;
            }
            if ((plen == 4 && dm_eq_ci_n(s + pstart, "root", 4)) ||
                (plen == 4 && dm_eq_ci_n(s + pstart, "host", 4))) {
                if (n->tag != TAG_HTML && node != doc->html_node)
                    return 0;
            } else if ((plen == 4 && dm_eq_ci_n(s + pstart, "link", 4)) ||
                       (plen == 8 && dm_eq_ci_n(s + pstart, "any-link", 8))) {
                if (n->tag != TAG_A || !dom_attr_has(doc, node, "href"))
                    return 0;
            } else if (plen == 7 && dm_eq_ci_n(s + pstart, "visited", 7)) {
                if (!(n->pseudo & DOM_PS_VISITED))
                    return 0;
            } else if (plen == 5 && dm_eq_ci_n(s + pstart, "hover", 5)) {
                if (!(n->pseudo & DOM_PS_HOVER))
                    return 0;
            } else if ((plen == 5 && dm_eq_ci_n(s + pstart, "focus", 5)) ||
                       (plen == 13 && dm_eq_ci_n(s + pstart, "focus-visible", 13)) ||
                       (plen == 12 && dm_eq_ci_n(s + pstart, "focus-within", 12))) {
                if (!(n->pseudo & DOM_PS_FOCUS))
                    return 0;
            } else if (plen == 6 && dm_eq_ci_n(s + pstart, "active", 6)) {
                if (!(n->pseudo & DOM_PS_ACTIVE))
                    return 0;
            } else if (plen == 7 && dm_eq_ci_n(s + pstart, "checked", 7)) {
                if (!(n->flags & DOM_F_CHECKED))
                    return 0;
            } else if (plen == 8 && dm_eq_ci_n(s + pstart, "disabled", 8)) {
                if (!(n->flags & DOM_F_DISABLED))
                    return 0;
            } else if (plen == 7 && dm_eq_ci_n(s + pstart, "enabled", 7)) {
                if (n->flags & DOM_F_DISABLED)
                    return 0;
            } else if (plen == 11 && dm_eq_ci_n(s + pstart, "first-child", 11)) {
                int prv = n->prev_sib;
                while (prv >= 0 && doc->nodes[prv].type != DOM_ELEMENT)
                    prv = doc->nodes[prv].prev_sib;
                if (prv >= 0)
                    return 0;
            } else if (plen == 10 && dm_eq_ci_n(s + pstart, "last-child", 10)) {
                int nxt = n->next_sib;
                while (nxt >= 0 && doc->nodes[nxt].type != DOM_ELEMENT)
                    nxt = doc->nodes[nxt].next_sib;
                if (nxt >= 0)
                    return 0;
            } else if (plen == 10 && dm_eq_ci_n(s + pstart, "only-child", 10)) {
                int prv = n->prev_sib, nxt = n->next_sib;
                while (prv >= 0 && doc->nodes[prv].type != DOM_ELEMENT) prv = doc->nodes[prv].prev_sib;
                while (nxt >= 0 && doc->nodes[nxt].type != DOM_ELEMENT) nxt = doc->nodes[nxt].next_sib;
                if (prv >= 0 || nxt >= 0)
                    return 0;
            } else if (plen == 13 && dm_eq_ci_n(s + pstart, "first-of-type", 13)) {
                for (int prv = n->prev_sib; prv >= 0; prv = doc->nodes[prv].prev_sib)
                    if (doc->nodes[prv].type == DOM_ELEMENT && doc->nodes[prv].tag == n->tag)
                        return 0;
            } else if (plen == 12 && dm_eq_ci_n(s + pstart, "last-of-type", 12)) {
                for (int nxt = n->next_sib; nxt >= 0; nxt = doc->nodes[nxt].next_sib)
                    if (doc->nodes[nxt].type == DOM_ELEMENT && doc->nodes[nxt].tag == n->tag)
                        return 0;
            } else if (plen == 5 && dm_eq_ci_n(s + pstart, "empty", 5)) {
                for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
                    if (doc->nodes[c].type == DOM_ELEMENT) return 0;
                    if (doc->nodes[c].type == DOM_TEXT && dom_str(doc, doc->nodes[c].name_or_text)[0]) return 0;
                }
            } else if (plen == 9 && dm_eq_ci_n(s + pstart, "nth-child", 9)) {
                int pos_idx = 1;
                for (int prv = n->prev_sib; prv >= 0; prv = doc->nodes[prv].prev_sib)
                    if (doc->nodes[prv].type == DOM_ELEMENT) pos_idx++;
                int as = arg_start, ae = arg_start + arg_len;
                while (as < ae && dm_ws((u8)s[as])) as++;
                while (ae > as && dm_ws((u8)s[ae - 1])) ae--;
                if (ae - as == 3 && dm_eq_ci_n(s + as, "odd", 3)) {
                    if ((pos_idx & 1) == 0) return 0;
                } else if (ae - as == 4 && dm_eq_ci_n(s + as, "even", 4)) {
                    if ((pos_idx & 1) != 0) return 0;
                } else {
                    /* Parse CSS An+B microsyntax: e.g. 3, 2n, 2n+1, 3n-1, -n+3, n+2 */
                    int k = as, n_pos = -1;
                    for (int m = as; m < ae; m++) {
                        if (s[m] == 'n' || s[m] == 'N') { n_pos = m; break; }
                    }
                    if (n_pos < 0) {
                        int want = 0, sign = 1;
                        if (k < ae && (s[k] == '+' || s[k] == '-')) { sign = (s[k] == '-') ? -1 : 1; k++; }
                        if (k >= ae) return 0;
                        for (; k < ae; k++) {
                            if (s[k] < '0' || s[k] > '9') return 0;
                            want = want * 10 + (s[k] - '0');
                        }
                        if (pos_idx != sign * want) return 0;
                    } else {
                        int a_sign = 1, a_val = 0, has_a_dig = 0;
                        if (k < n_pos && (s[k] == '+' || s[k] == '-')) { a_sign = (s[k] == '-') ? -1 : 1; k++; }
                        for (; k < n_pos; k++) {
                            if (s[k] < '0' || s[k] > '9') return 0;
                            has_a_dig = 1;
                            a_val = a_val * 10 + (s[k] - '0');
                        }
                        int step_a = a_sign * (has_a_dig ? a_val : 1);
                        int b_val = 0;
                        k = n_pos + 1;
                        while (k < ae && dm_ws((u8)s[k])) k++;
                        if (k < ae) {
                            int b_sign = 1;
                            if (s[k] == '+' || s[k] == '-') { b_sign = (s[k] == '-') ? -1 : 1; k++; }
                            else return 0;
                            while (k < ae && dm_ws((u8)s[k])) k++;
                            if (k >= ae) return 0;
                            for (; k < ae; k++) {
                                if (s[k] < '0' || s[k] > '9') return 0;
                                b_val = b_val * 10 + (s[k] - '0');
                            }
                            b_val *= b_sign;
                        }
                        if (step_a == 0) {
                            if (pos_idx != b_val) return 0;
                        } else if (step_a > 0) {
                            int diff = pos_idx - b_val;
                            if (diff < 0 || (diff % step_a) != 0) return 0;
                        } else {
                            int diff = b_val - pos_idx;
                            if (diff < 0 || (diff % (-step_a)) != 0) return 0;
                        }
                    }
                }
            } else if (plen == 17 && dm_eq_ci_n(s + pstart, "placeholder-shown", 17)) {
                if (n->tag != TAG_INPUT && n->tag != TAG_TEXTAREA)
                    return 0;
                const char *ph = dom_attr_get(doc, node, "placeholder");
                if (!ph || !ph[0])
                    return 0;
                const char *iv = dom_input_value(doc, node);
                if (iv && iv[0])
                    return 0;
            } else if (plen == 8 && dm_eq_ci_n(s + pstart, "required", 8)) {
                if (!dom_attr_has(doc, node, "required"))
                    return 0;
            } else if (plen == 8 && dm_eq_ci_n(s + pstart, "optional", 8)) {
                if (dom_attr_has(doc, node, "required"))
                    return 0;
            } else if (plen == 9 && dm_eq_ci_n(s + pstart, "read-only", 9)) {
                if ((n->tag == TAG_INPUT || n->tag == TAG_TEXTAREA) &&
                    !dom_attr_has(doc, node, "readonly") && !(n->flags & DOM_F_DISABLED))
                    return 0;
            } else if (plen == 10 && dm_eq_ci_n(s + pstart, "read-write", 10)) {
                if ((n->tag != TAG_INPUT && n->tag != TAG_TEXTAREA) ||
                    dom_attr_has(doc, node, "readonly") || (n->flags & DOM_F_DISABLED))
                    return 0;
            } else if ((plen == 2 && dm_eq_ci_n(s + pstart, "is", 2)) ||
                       (plen == 5 && dm_eq_ci_n(s + pstart, "where", 5))) {
                if (arg_len <= 0 || !match_selector_list_slice(doc, node, s + arg_start, arg_len, depth + 1))
                    return 0;
            } else if (plen == 3 && dm_eq_ci_n(s + pstart, "not", 3)) {
                if (arg_len > 0 && match_selector_list_slice(doc, node, s + arg_start, arg_len, depth + 1))
                    return 0;
            } else {
                /* Unknown pseudo-class -> non-matching */
                return 0;
            }
        } else {
            return 0;
        }
    }
    return 1;
}

struct sel_part {
    int start, len;
    char comb;  /* ' ' descendant, '>' direct child, '+' adjacent sibling, '~' general sibling */
};

static int match_single_selector_d(const struct dom_doc *doc, int node, const char *s, int slen, int depth)
{
    if (depth > 6)
        return 0;
    struct sel_part parts[16];
    int np = 0;
    int i = 0;
    char pending_comb = ' ';

    while (i < slen && dm_ws((u8)s[i]))
        i++;
    /* Relative selector starting with '>' inside :is(> .foo) / :where(> div) */
    if (i < slen && (s[i] == '>' || s[i] == '+' || s[i] == '~')) {
        pending_comb = s[i++];
        while (i < slen && dm_ws((u8)s[i])) i++;
    }
    while (i < slen && np < 16) {
        int start = i;
        int brk = 0, par = 0;
        while (i < slen) {
            char c = s[i];
            if (c == '\\' && i + 1 < slen) { i += 2; continue; }
            if (c == '[') brk++;
            else if (c == ']' && brk > 0) brk--;
            else if (c == '(') par++;
            else if (c == ')' && par > 0) par--;
            else if (!brk && !par && (dm_ws((u8)c) || c == '>' || c == '+' || c == '~'))
                break;
            i++;
        }
        if (i == start)
            return 0;
        parts[np].start = start;
        parts[np].len = i - start;
        parts[np].comb = pending_comb;
        np++;

        pending_comb = ' ';
        while (i < slen && (dm_ws((u8)s[i]) || s[i] == '>' || s[i] == '+' || s[i] == '~')) {
            if (s[i] == '>' || s[i] == '+' || s[i] == '~')
                pending_comb = s[i];
            i++;
        }
    }
    if (np == 0)
        return 0;

    int cur = node;
    if (!match_compound_d(doc, cur, s + parts[np - 1].start, parts[np - 1].len, depth))
        return 0;

    for (int k = np - 1; k >= 1; k--) {
        char comb = parts[k].comb;
        const struct sel_part *want = &parts[k - 1];
        if (comb == '>') {
            cur = doc->nodes[cur].parent;
            if (cur <= 0 || !match_compound_d(doc, cur, s + want->start, want->len, depth))
                return 0;
        } else if (comb == '+') {
            int prv = doc->nodes[cur].prev_sib;
            while (prv >= 0 && doc->nodes[prv].type != DOM_ELEMENT)
                prv = doc->nodes[prv].prev_sib;
            if (prv <= 0 || !match_compound_d(doc, prv, s + want->start, want->len, depth))
                return 0;
            cur = prv;
        } else if (comb == '~') {
            int prv = doc->nodes[cur].prev_sib, ok = 0;
            while (prv >= 0) {
                if (doc->nodes[prv].type == DOM_ELEMENT &&
                    match_compound_d(doc, prv, s + want->start, want->len, depth)) {
                    cur = prv;
                    ok = 1;
                    break;
                }
                prv = doc->nodes[prv].prev_sib;
            }
            if (!ok)
                return 0;
        } else {
            int anc = doc->nodes[cur].parent, ok = 0;
            while (anc > 0) {
                if (match_compound_d(doc, anc, s + want->start, want->len, depth)) {
                    cur = anc;
                    ok = 1;
                    break;
                }
                anc = doc->nodes[anc].parent;
            }
            if (!ok)
                return 0;
        }
    }
    return 1;
}

static int match_selector_list_slice(const struct dom_doc *doc, int node, const char *s, int len, int depth)
{
    if (!s || len <= 0 || depth > 6 || node <= 0 || (u32)node >= doc->node_count)
        return 0;
    int i = 0;
    while (i < len) {
        int start = i, brk = 0, par = 0;
        while (i < len) {
            if (s[i] == '\\' && i + 1 < len) { i += 2; continue; }
            if (s[i] == '[') brk++;
            else if (s[i] == ']' && brk > 0) brk--;
            else if (s[i] == '(') par++;
            else if (s[i] == ')' && par > 0) par--;
            else if (s[i] == ',' && !brk && !par) break;
            i++;
        }
        if (match_single_selector_d(doc, node, s + start, i - start, depth))
            return 1;
        if (i < len && s[i] == ',')
            i++;
    }
    return 0;
}

int dom_matches_selector(const struct dom_doc *doc, int node, const char *selector)
{
    if (!selector || node <= 0 || (u32)node >= doc->node_count)
        return 0;
    return match_selector_list_slice(doc, node, selector, dm_len(selector), 0);
}

int dom_matches_rule_sel(const struct dom_doc *doc, int node, const char *s, int slen, int simple_only);
int dom_matches_rule_sel(const struct dom_doc *doc, int node, const char *s, int slen, int simple_only)
{
    if (!s || slen <= 0 || node <= 0 || (u32)node >= doc->node_count)
        return 0;
    if (simple_only)
        return match_compound_d(doc, node, s, slen, 0);
    return match_single_selector_d(doc, node, s, slen, 0);
}

int dom_get_element_by_id(const struct dom_doc *doc, const char *id)
{
    if (!id || !id[0])
        return -1;
    for (u32 i = 1; i < doc->node_count; i++) {
        if (doc->nodes[i].type == DOM_ELEMENT && doc->nodes[i].id_off &&
            dm_eq(dom_str(doc, doc->nodes[i].id_off), id))
            return (int)i;
    }
    return -1;
}

static int is_ident_char_q(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

int dom_query_selector_all(const struct dom_doc *doc, int root, const char *selector, s16 *out, int max_out)
{
    if (!doc || !selector || !out || max_out <= 0)
        return 0;
    int start_root = root < 0 ? doc->root : root;
    if (start_root < 0 || (u32)start_root >= doc->node_count)
        return 0;

    while (*selector && dm_ws((u8)*selector)) selector++;
    int slen = dm_len(selector);
    while (slen > 0 && dm_ws((u8)selector[slen - 1])) slen--;
    if (slen <= 0)
        return 0;

    /* Classify selector once before walking the subtree (O(1) stack, zero recursion) */
    int kind = 0; /* 0=general list, 1=#id, 2=.class, 3=tag, 4=single selector with subject bloom */
    u8  want_tag = TAG_UNKNOWN;
    u32 req_bloom = 0;
    int req_id = 0;
    char tok_buf[96];

    int has_comma = 0, brk = 0, par = 0, has_comb_or_special = 0;
    for (int i = 0; i < slen; i++) {
        char c = selector[i];
        if (c == '\\' && i + 1 < slen) { i++; has_comb_or_special = 1; continue; }
        if (c == '[') { brk++; has_comb_or_special = 1; }
        else if (c == ']' && brk > 0) brk--;
        else if (c == '(') { par++; has_comb_or_special = 1; }
        else if (c == ')' && par > 0) par--;
        else if (!brk && !par) {
            if (c == ',') { has_comma = 1; break; }
            if (dm_ws((u8)c) || c == '>' || c == '+' || c == '~' || c == ':' || c == '*')
                has_comb_or_special = 1;
        }
    }

    if (!has_comma && !has_comb_or_special && slen < 94) {
        if (selector[0] == '#' && slen > 1) {
            int pure = 1;
            for (int k = 1; k < slen; k++) if (!is_ident_char_q(selector[k])) { pure = 0; break; }
            if (pure) {
                for (int k = 1; k < slen; k++) tok_buf[k - 1] = selector[k];
                tok_buf[slen - 1] = 0;
                kind = 1;
            }
        } else if (selector[0] == '.' && slen > 1) {
            int pure = 1;
            for (int k = 1; k < slen; k++) if (!is_ident_char_q(selector[k])) { pure = 0; break; }
            if (pure) {
                for (int k = 1; k < slen; k++) tok_buf[k - 1] = selector[k];
                tok_buf[slen - 1] = 0;
                req_bloom = dom_cls_tok_bloom(tok_buf, slen - 1);
                kind = 2;
            }
        } else if (is_ident_char_q(selector[0])) {
            int pure = 1;
            for (int k = 0; k < slen; k++) if (!is_ident_char_q(selector[k])) { pure = 0; break; }
            if (pure) {
                want_tag = dom_tag_from_name(selector, slen);
                if (want_tag != TAG_UNKNOWN)
                    kind = 3;
            }
        }
    }

    if (kind == 0 && !has_comma) {
        /* Extract rightmost subject compound filter (tag / class bloom / id presence) */
        int subj_s = slen;
        brk = 0; par = 0;
        while (subj_s > 0) {
            char c = selector[subj_s - 1];
            if (c == ']') brk++;
            else if (c == '[' && brk > 0) brk--;
            else if (c == ')') par++;
            else if (c == '(' && par > 0) par--;
            else if (!brk && !par && (dm_ws((u8)c) || c == '>' || c == '+' || c == '~'))
                break;
            subj_s--;
        }
        int p = subj_s;
        if (p < slen && is_ident_char_q(selector[p])) {
            int ts = p;
            while (p < slen && is_ident_char_q(selector[p])) p++;
            want_tag = dom_tag_from_name(selector + ts, p - ts);
        }
        while (p < slen) {
            char c = selector[p];
            if (c == '[') {
                p++;
                while (p < slen && selector[p] != ']') p++;
                if (p < slen) p++;
            } else if (c == ':') {
                /* Subject has pseudo-class (:not/:is) -> avoid over-filtering classes inside parens */
                p++;
                while (p < slen && is_ident_char_q(selector[p])) p++;
                if (p < slen && selector[p] == '(') {
                    int d = 1; p++;
                    while (p < slen && d > 0) {
                        if (selector[p] == '(') d++;
                        else if (selector[p] == ')') d--;
                        p++;
                    }
                }
            } else if (c == '.') {
                p++;
                int cs = p;
                while (p < slen && is_ident_char_q(selector[p])) p++;
                if (p > cs) req_bloom |= dom_cls_tok_bloom(selector + cs, p - cs);
            } else if (c == '#') {
                p++;
                int ids = p;
                while (p < slen && is_ident_char_q(selector[p])) p++;
                if (p > ids) req_id = 1;
            } else {
                p++;
            }
        }
        kind = 4;
    }

    int found = 0;
    int cur = doc->nodes[start_root].first_child;
    while (cur >= 0) {
        const struct dom_node *n = &doc->nodes[cur];
        if (n->type == DOM_ELEMENT) {
            int match = 0;
            if (kind == 1) {
                match = n->id_off && dm_eq(dom_str(doc, n->id_off), tok_buf);
            } else if (kind == 2) {
                match = ((n->cls_bloom & req_bloom) == req_bloom) && dom_class_has(doc, cur, tok_buf);
            } else if (kind == 3) {
                match = (n->tag == want_tag);
            } else if (kind == 4) {
                if ((want_tag == TAG_UNKNOWN || n->tag == want_tag) &&
                    ((n->cls_bloom & req_bloom) == req_bloom) &&
                    (!req_id || n->id_off != 0)) {
                    match = match_single_selector_d(doc, cur, selector, slen, 0);
                }
            } else {
                match = match_selector_list_slice(doc, cur, selector, slen, 0);
            }
            if (match) {
                out[found++] = (s16)cur;
                if (found >= max_out)
                    return found;
            }
        }
        if (n->first_child >= 0) {
            cur = n->first_child;
        } else {
            while (cur >= 0 && cur != start_root && doc->nodes[cur].next_sib < 0)
                cur = doc->nodes[cur].parent;
            if (cur < 0 || cur == start_root)
                break;
            cur = doc->nodes[cur].next_sib;
        }
    }
    return found;
}

int dom_query_selector(const struct dom_doc *doc, int root, const char *selector)
{
    s16 one = -1;
    return dom_query_selector_all(doc, root, selector, &one, 1) > 0 ? one : -1;
}
