/* html_dom.h: HTML5-style forgiving parser, charset & entity decoder, and
   live mutable DOM tree for AliBrowser (CSS selector matching + JS DOM APIs).
   Zero static .bss: arena lives at DOM_ARENA_PHYS (0x02400000, 7 MB). */
#ifndef DEMO_HTML_DOM_H
#define DEMO_HTML_DOM_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed short s16;
typedef signed int s32;

#define DOM_ARENA_PHYS   0x02400000u
#define DOM_ARENA_SIZE   0x00700000u    /* 7 MB */

#define DOM_MAX_NODES    28672
#define DOM_MAX_ATTRS    49152
#define DOM_STR_POOL_CAP 0x00360000u    /* 3.375 MB string pool (deduplicated tag/attr names) */

enum {
    DOM_DOCUMENT = 0,
    DOM_ELEMENT  = 1,
    DOM_TEXT     = 2,
    DOM_COMMENT  = 3
};

enum {
    TAG_UNKNOWN = 0,
    TAG_HTML, TAG_HEAD, TAG_BODY, TAG_TITLE, TAG_STYLE, TAG_LINK, TAG_META, TAG_BASE,
    TAG_SCRIPT, TAG_NOSCRIPT, TAG_TEMPLATE,
    TAG_DIV, TAG_MAIN, TAG_HEADER, TAG_FOOTER, TAG_NAV, TAG_SECTION, TAG_ARTICLE, TAG_ASIDE,
    TAG_P, TAG_H1, TAG_H2, TAG_H3, TAG_H4, TAG_H5, TAG_H6,
    TAG_UL, TAG_OL, TAG_LI, TAG_DL, TAG_DT, TAG_DD,
    TAG_BLOCKQUOTE, TAG_PRE, TAG_CODE, TAG_KBD, TAG_SAMP, TAG_HR, TAG_BR, TAG_WBR,
    TAG_A, TAG_SPAN, TAG_B, TAG_STRONG, TAG_I, TAG_EM, TAG_U, TAG_S, TAG_DEL, TAG_INS,
    TAG_SMALL, TAG_BIG, TAG_SUB, TAG_SUP, TAG_MARK, TAG_ABBR, TAG_TIME, TAG_Q, TAG_CITE,
    TAG_IMG, TAG_PICTURE, TAG_SOURCE,
    TAG_SVG, TAG_G, TAG_DEFS, TAG_SYMBOL, TAG_MASK, TAG_PATH, TAG_RECT, TAG_CIRCLE, TAG_ELLIPSE, TAG_LINE, TAG_POLYGON, TAG_POLYLINE,
    TAG_CANVAS, TAG_FIGURE, TAG_FIGCAPTION, TAG_DETAILS, TAG_SUMMARY,
    TAG_TABLE, TAG_THEAD, TAG_TBODY, TAG_TFOOT, TAG_TR, TAG_TH, TAG_TD, TAG_CAPTION, TAG_COL, TAG_COLGROUP,
    TAG_FORM, TAG_INPUT, TAG_BUTTON, TAG_TEXTAREA, TAG_SELECT, TAG_OPTGROUP, TAG_OPTION, TAG_LABEL, TAG_FIELDSET, TAG_LEGEND,
    TAG_CENTER, TAG_FONT, TAG_IFRAME,
    TAG_COUNT
};

struct dom_attr {
    u32 name_off;       /* lowercase attribute name in string pool */
    u32 val_off;        /* decoded attribute value in string pool */
    s32 next_attr;      /* next attribute index on same element, -1 end */
};

struct dom_node {
    u8  type;           /* DOM_DOCUMENT, DOM_ELEMENT, DOM_TEXT, DOM_COMMENT */
    u8  tag;            /* TAG_* */
    u8  flags;          /* bit0=checked, bit1=disabled, bit2=hidden, bit3=open, bit4=dirty_val */
    u8  pseudo;         /* bit0=hover, bit1=focus, bit2=active, bit3=visited */
    s16 parent;         /* -1 for root */
    s16 first_child;
    s16 last_child;
    s16 prev_sib;
    s16 next_sib;
    u16 tag_name_len;
    u32 name_or_text;   /* DOM_TEXT: UTF-8 text in pool; DOM_ELEMENT: lowercase tag name */
    s32 first_attr;     /* head of dom_attr linked list, -1 none */
    u32 id_off;         /* cached `id` value in pool (0 if none) */
    u32 class_off;      /* cached `class` value in pool (0 if none) */
    u32 cls_bloom;      /* 32-bit class token Bloom filter (kept in sync with class_off) */
    u32 style_off;      /* cached inline `style` value in pool (0 if none) */
    u32 val_off;        /* mutable input/textarea value in pool (0 if unset) */
    s16 box_x, box_y;   /* latest layout bounding box (document coords) for JS getBoundingClientRect */
    u16 box_w, box_h;
    s16 canvas_slot;    /* >=0 index into canvas surface table if TAG_CANVAS */
    s16 selected_idx;   /* for TAG_SELECT */
};

#define DOM_F_CHECKED   0x01u
#define DOM_F_DISABLED  0x02u
#define DOM_F_HIDDEN    0x04u
#define DOM_F_OPEN      0x08u
#define DOM_F_VAL_SET   0x10u
#define DOM_F_HAS_CLICK 0x20u

#define DOM_PS_HOVER    0x01u
#define DOM_PS_FOCUS    0x02u
#define DOM_PS_ACTIVE   0x04u
#define DOM_PS_VISITED  0x08u

struct dom_doc {
    u32 magic;
    s16 root;           /* 0 = DOM_DOCUMENT node */
    s16 html_node;
    s16 head_node;
    s16 body_node;
    u32 node_count;
    u32 attr_count;
    u32 str_used;
    u32 dirty_gen;      /* incremented on any DOM/style/value mutation */
    char title[160];
    char base_url[1024];
    u32  tag_str_off[TAG_COUNT];
    u32  common_attr_off[32];
    struct dom_node nodes[DOM_MAX_NODES];
    struct dom_attr attrs[DOM_MAX_ATTRS];
    char str_pool[DOM_STR_POOL_CAP];
};

struct dom_doc *dom_arena(void);
void dom_reset(struct dom_doc *doc, const char *base_url);

/* Parse full HTML document (auto-detecting UTF-8 / ISO-8859-2 / Win-1250 / Win-1252) */
void dom_parse_html(struct dom_doc *doc, const u8 *raw, u32 len, const char *http_charset);

/* Parse HTML fragment as children of `parent_idx` (replaces existing children) */
void dom_set_inner_html(struct dom_doc *doc, int parent_idx, const char *html_utf8);

/* Tag lookup helpers */
u8          dom_tag_from_name(const char *name, int len);
const char *dom_tag_name(const struct dom_doc *doc, int node_idx);

/* String pool & tree mutation */
u32         dom_intern(struct dom_doc *doc, const char *s, int len);
const char *dom_str(const struct dom_doc *doc, u32 off);
int         dom_create_element(struct dom_doc *doc, const char *tag_name);
int         dom_create_text(struct dom_doc *doc, const char *text);
void        dom_append_child(struct dom_doc *doc, int parent, int child);
void        dom_insert_before(struct dom_doc *doc, int parent, int child, int ref_child);
void        dom_remove_node(struct dom_doc *doc, int node);
void        dom_clear_children(struct dom_doc *doc, int parent);

/* Attributes, classes, textContent & form values */
const char *dom_attr_get(const struct dom_doc *doc, int node, const char *name);
int         dom_attr_has(const struct dom_doc *doc, int node, const char *name);
void        dom_attr_set(struct dom_doc *doc, int node, const char *name, const char *val);
void        dom_attr_remove(struct dom_doc *doc, int node, const char *name);

int         dom_class_has(const struct dom_doc *doc, int node, const char *cls);
void        dom_class_add(struct dom_doc *doc, int node, const char *cls);
void        dom_class_remove(struct dom_doc *doc, int node, const char *cls);
int         dom_class_toggle(struct dom_doc *doc, int node, const char *cls);

int         dom_get_text_content(const struct dom_doc *doc, int node, char *out, int cap);
void        dom_set_text_content(struct dom_doc *doc, int node, const char *text);

const char *dom_input_value(const struct dom_doc *doc, int node);
void        dom_set_input_value(struct dom_doc *doc, int node, const char *val);

/* CSS Selector matching & DOM queries */
int dom_matches_selector(const struct dom_doc *doc, int node, const char *selector);
int dom_get_element_by_id(const struct dom_doc *doc, const char *id);
int dom_query_selector(const struct dom_doc *doc, int root, const char *selector);
int dom_query_selector_all(const struct dom_doc *doc, int root, const char *selector, s16 *out, int max_out);

/* Decode HTML character references in a string slice into UTF-8 */
int dom_decode_entities(const char *src, int len, char *dst, int cap);

#endif
