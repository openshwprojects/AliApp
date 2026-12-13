/* js_engine.c: Embedded ES6-subset JavaScript engine + DOM/Event/Timer/Fetch/Canvas2D
   runtime for AliBrowser.
   Zero static .bss, zero floating-point, zero libgcc 64-bit division (-nostdlib safe).
   Arena lives at JS_ARENA_PHYS (0x03500000, 8 MB). */

#ifdef WEB_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "hw.h"
#endif

#include "web_fetch.h"
#include "js_engine.h"

typedef signed long long s64;
typedef unsigned long long u64;

#define JS_SCALE 10000LL   /* Fixed-point scale: 1.0 == 10000 (4 decimal digits, ±9e14 range) */

/* ---- Pure-integer helpers & 64-bit division without libgcc ---- */

static int js_isspace(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }
static int js_isdigit(int c) { return c >= '0' && c <= '9'; }
static int js_isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$'; }
static int js_isalnum(int c) { return js_isalpha(c) || js_isdigit(c); }
static int js_tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int js_toupper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

static int js_strlen(const char *s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void js_memcpy(void *d, const void *s, u32 n)
{
    u8 *dp = (u8 *)d;
    const u8 *sp = (const u8 *)s;
    if (n >= 16 && (((unsigned long)dp | (unsigned long)sp) & 3u) == 0) {
        u32 *d32 = (u32 *)dp;
        const u32 *s32 = (const u32 *)sp;
        while (n >= 16) {
            d32[0] = s32[0]; d32[1] = s32[1]; d32[2] = s32[2]; d32[3] = s32[3];
            d32 += 4; s32 += 4; n -= 16;
        }
        while (n >= 4) { *d32++ = *s32++; n -= 4; }
        dp = (u8 *)d32;
        sp = (const u8 *)s32;
    }
    while (n--) *dp++ = *sp++;
}

static void js_memset(void *d, int v, u32 n)
{
    u8 *dp = (u8 *)d;
    u8 b = (u8)v;
    while (n && ((unsigned long)dp & 3u)) { *dp++ = b; n--; }
    if (n >= 16) {
        u32 w = (u32)b * 0x01010101u;
        u32 *d32 = (u32 *)dp;
        while (n >= 16) {
            d32[0] = w; d32[1] = w; d32[2] = w; d32[3] = w;
            d32 += 4; n -= 16;
        }
        while (n >= 4) { *d32++ = w; n -= 4; }
        dp = (u8 *)d32;
    }
    while (n--) *dp++ = b;
}

static int js_strcmp(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *a == *b) { a++; b++; }
    return (u8)*a - (u8)*b;
}

static int js_strncmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if ((u8)a[i] != (u8)b[i] || !a[i]) return (u8)a[i] - (u8)b[i];
    }
    return 0;
}

static int js_strncasecmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int ca = js_tolower((u8)a[i]), cb = js_tolower((u8)b[i]);
        if (ca != cb || !ca) return ca - cb;
    }
    return 0;
}

/* 64-bit unsigned division & remainder without libgcc __udivdi3 / __umoddi3 */
static u64 u64_divmod(u64 num, u64 den, u64 *rem_out)
{
    if (den == 0) {
        if (rem_out) *rem_out = 0;
        return 0x7FFFFFFFFFFFFFFFULL;
    }
    if (num < den) {
        if (rem_out) *rem_out = num;
        return 0;
    }
    /* Fast 32-bit hardware path when both fit in u32 */
    if ((num >> 32) == 0 && (den >> 32) == 0) {
        u32 n32 = (u32)num, d32 = (u32)den;
        if (rem_out) *rem_out = (u64)(n32 % d32);
        return (u64)(n32 / d32);
    }
    /* Fast 3-limb u32 short division for small divisors (e.g. JS_SCALE=10000, 10) */
    if (den <= 0xFFFFULL) {
        u32 d = (u32)den;
        u32 top = (u32)(num >> 32);
        u32 q_hi = top / d;
        u32 r = top % d;
        u32 mid = (r << 16) | (u32)((num >> 16) & 0xFFFFu);
        u32 q_mid = mid / d;
        r = mid % d;
        u32 bot = (r << 16) | (u32)(num & 0xFFFFu);
        u32 q_lo = bot / d;
        if (rem_out) *rem_out = (u64)(bot % d);
        return ((u64)q_hi << 32) | ((u64)q_mid << 16) | (u64)q_lo;
    }
    u64 q = 0, r = 0;
    for (int i = 0; i < 64; i++) {
        r = (r << 1) | (num >> 63);
        num <<= 1;
        q <<= 1;
        if (r >= den) {
            r -= den;
            q |= 1ULL;
        }
    }
    if (rem_out) *rem_out = r;
    return q;
}

static s64 s64_div(s64 a, s64 b)
{
    if (b == 0) return a >= 0 ? 0x3FFFFFFFFFFFFFFFLL : -0x3FFFFFFFFFFFFFFFLL;
    int neg = (a < 0) ^ (b < 0);
    u64 ua = a < 0 ? (u64)(-(a + 1)) + 1ULL : (u64)a;
    u64 ub = b < 0 ? (u64)(-(b + 1)) + 1ULL : (u64)b;
    u64 q = u64_divmod(ua, ub, 0);
    return neg ? -(s64)q : (s64)q;
}

static s64 s64_mod(s64 a, s64 b)
{
    if (b == 0) return 0;
    int neg = (a < 0);
    u64 ua = a < 0 ? (u64)(-(a + 1)) + 1ULL : (u64)a;
    u64 ub = b < 0 ? (u64)(-(b + 1)) + 1ULL : (u64)b;
    u64 r = 0;
    u64_divmod(ua, ub, &r);
    return neg ? -(s64)r : (s64)r;
}

/* Fixed-point (x10000) multiply without overflow on normal values */
static s64 fp_mul(s64 a, s64 b)
{
    int neg = (a < 0) ^ (b < 0);
    u64 ua = a < 0 ? (u64)(-a) : (u64)a;
    u64 ub = b < 0 ? (u64)(-b) : (u64)b;
    u64 qa_rem = 0;
    u64 qa = u64_divmod(ua, (u64)JS_SCALE, &qa_rem);
    u64 qb_rem = 0;
    u64 qb = u64_divmod(ub, (u64)JS_SCALE, &qb_rem);
    u64 frac_prod = u64_divmod(qa_rem * qb_rem + 5000ULL, (u64)JS_SCALE, 0);
    u64 res = qa * ub + qa_rem * qb + frac_prod;
    return neg ? -(s64)res : (s64)res;
}

static s64 fp_div(s64 a, s64 b)
{
    if (b == 0) return 0;
    int neg = (a < 0) ^ (b < 0);
    u64 ua = a < 0 ? (u64)(-a) : (u64)a;
    u64 ub = b < 0 ? (u64)(-b) : (u64)b;
    if (ua < (0x7FFFFFFFFFFFFFFFULL >> 14)) {
        u64 q = u64_divmod(ua * (u64)JS_SCALE, ub, 0);
        return neg ? -(s64)q : (s64)q;
    }
    u64 rem = 0;
    u64 whole = u64_divmod(ua, ub, &rem);
    u64 frac = u64_divmod(rem * (u64)JS_SCALE, ub, 0);
    u64 q = whole * (u64)JS_SCALE + frac;
    return neg ? -(s64)q : (s64)q;
}

/* Sine approximation in fixed-point (input `rad_fp` in radians * 10000, returns -10000..+10000) */
static s64 fp_sin(s64 rad_fp)
{
    const s64 TWO_PI = 62832LL, PI = 31416LL, HALF_PI = 15708LL;
    s64 x = s64_mod(rad_fp, TWO_PI);
    if (x < 0) x += TWO_PI;
    int neg = 0;
    if (x >= PI) { x -= PI; neg = 1; }
    if (x > HALF_PI) x = PI - x;
    /* Bhaskara I's formula: sin(x) ~= 16 x (pi - x) / (5 pi^2 - 4 x (pi - x)), < 0.0016 max error! */
    s64 p = x * (PI - x); /* up to 15708 * 15708 = 246,741,264 (fits in s32!) */
    s64 num = 16LL * p * JS_SCALE;
    s64 den = 5LL * PI * PI - 4LL * p;
    s64 y = s64_div(num, den);
    return neg ? -y : y;
}

static s64 fp_cos(s64 rad_fp)
{
    return fp_sin(rad_fp + 15708LL);
}

static s64 fp_sqrt(s64 v_fp)
{
    if (v_fp <= 0) return 0;
    /* sqrt(v_fp / 10000) * 10000 = sqrt(v_fp * 10000) */
    u64 n = (u64)v_fp * (u64)JS_SCALE;
    u64 x = n, y = (x + 1ULL) >> 1;
    for (int i = 0; i < 40 && y < x; i++) {
        x = y;
        y = (x + u64_divmod(n, x, 0)) >> 1;
    }
    return (s64)x;
}

/* Parse JS numeric literal or string to fixed-point s64 (*ok = 1 if valid, 0 if NaN) */
static s64 js_parse_num_str(const char *s, int len, int radix, int *ok)
{
    if (ok) *ok = 0;
    if (!s) return 0;
    int i = 0;
    while (i < len && js_isspace((u8)s[i])) i++;
    if (i >= len) return 0;
    int neg = 0;
    if (s[i] == '-' || s[i] == '+') { neg = (s[i] == '-'); i++; }
    if (i >= len) return 0;

    if ((radix == 0 || radix == 16) && i + 2 <= len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        i += 2;
        radix = 16;
    }
    if (radix >= 2 && radix <= 36 && radix != 10) {
        s64 v = 0;
        int any = 0;
        while (i < len) {
            int c = s[i], d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
            if (d < 0 || d >= radix) break;
            v = v * radix + d;
            i++; any = 1;
        }
        if (ok) *ok = any;
        v *= JS_SCALE;
        return neg ? -v : v;
    }

    s64 whole = 0;
    int any = 0;
    while (i < len && js_isdigit((u8)s[i])) {
        if (whole < 90000000000000LL) whole = whole * 10 + (s[i] - '0');
        i++; any = 1;
    }
    s64 frac = 0;
    if (i < len && s[i] == '.') {
        i++;
        int mult = 1000;
        while (i < len && js_isdigit((u8)s[i])) {
            if (mult >= 1) { frac += (s[i] - '0') * mult; mult /= 10; }
            i++; any = 1;
        }
    }
    if (!any) return 0;
    s64 v = whole * JS_SCALE + frac;

    /* Scientific notation e.g. 1.5e3, 2e-2 */
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        int eneg = 0;
        if (i < len && (s[i] == '-' || s[i] == '+')) { eneg = (s[i] == '-'); i++; }
        int exp = 0;
        while (i < len && js_isdigit((u8)s[i])) {
            if (exp < 20) exp = exp * 10 + (s[i] - '0');
            i++;
        }
        for (int k = 0; k < exp && k < 12; k++) {
            v = eneg ? s64_div(v, 10) : (v * 10);
        }
    }
    if (ok) *ok = 1;
    return neg ? -v : v;
}

static int js_format_num(s64 v, char *buf, int cap)
{
    if (cap < 4) { if (cap > 0) buf[0] = 0; return 0; }
    int pos = 0;
    if (v < 0) { buf[pos++] = '-'; v = -v; }
    u64 frac = 0;
    u64 whole = u64_divmod((u64)v, (u64)JS_SCALE, &frac);
    char rev[28];
    int rl = 0;
    if (whole == 0) rev[rl++] = '0';
    else {
        while (whole > 0 && rl < 26) {
            u64 dig = 0;
            whole = u64_divmod(whole, 10ULL, &dig);
            rev[rl++] = (char)('0' + (int)dig);
        }
    }
    while (rl > 0 && pos + 1 < cap) buf[pos++] = rev[--rl];
    if (frac != 0 && pos + 6 < cap) {
        buf[pos++] = '.';
        u32 f = (u32)frac;
        char fd[4];
        fd[0] = (char)('0' + (f / 1000) % 10);
        fd[1] = (char)('0' + (f / 100) % 10);
        fd[2] = (char)('0' + (f / 10) % 10);
        fd[3] = (char)('0' + (f % 10));
        int flen = 4;
        while (flen > 1 && fd[flen - 1] == '0') flen--;
        for (int k = 0; k < flen && pos + 1 < cap; k++) buf[pos++] = fd[k];
    }
    buf[pos] = 0;
    return pos;
}

/* ---- JS Value, Object, Environment, AST & VM Structures ---- */

enum {
    JV_UNDEF = 0,
    JV_NULL,
    JV_BOOL,
    JV_NUM,
    JV_NAN,
    JV_STR,         /* str_off: high bit 0 = code_pool, high bit 1 = heap_str */
    JV_OBJ,         /* obj_idx into vm->objs (Object, Array, Function, Promise) */
    JV_DOM_NODE,    /* dom_node index in doc->nodes (-1 = document, -2 = window) */
    JV_DOM_STYLE,   /* el.style proxy for dom_node */
    JV_DOM_CLASS,   /* el.classList proxy for dom_node */
    JV_DOM_DATASET, /* el.dataset proxy for dom_node */
    JV_CANVAS_CTX,  /* 2D context for canvas slot */
    JV_BUILTIN      /* built-in C function id + bound receiver */
};

struct js_val {
    u8  type;
    u8  aux;
    s16 bound_id;   /* for JV_BUILTIN: receiver dom_node / obj_idx / canvas_slot */
    union {
        s64 num;
        u32 str_ref;
        s32 idx;
    } u;
};

static inline struct js_val jv_undef(void)   { struct js_val v = {JV_UNDEF, 0, 0, {0}}; return v; }
static inline struct js_val jv_null(void)    { struct js_val v = {JV_NULL, 0, 0, {0}}; return v; }
static inline struct js_val jv_nan(void)     { struct js_val v = {JV_NAN, 0, 0, {0}}; return v; }
static inline struct js_val jv_bool(int b)   { struct js_val v = {JV_BOOL, 0, 0, {b ? 1 : 0}}; return v; }
static inline struct js_val jv_num(s64 fp)   { struct js_val v = {JV_NUM, 0, 0, {fp}}; return v; }
static inline struct js_val jv_int(s32 n)    { struct js_val v = {JV_NUM, 0, 0, {(s64)n * JS_SCALE}}; return v; }
static inline struct js_val jv_dom(int node) { struct js_val v = {JV_DOM_NODE, 0, 0, {0}}; v.u.idx = node; return v; }

enum {
    JOBJ_PLAIN = 0,
    JOBJ_ARRAY,
    JOBJ_FUNC,
    JOBJ_XHR
};

struct js_obj {
    u8  kind;           /* JOBJ_* */
    u8  gc_mark;
    u16 pad;
    s32 first_prop;     /* head of js_prop linked list, -1 none */
    s32 arr_len;        /* for JOBJ_ARRAY; for JOBJ_FUNC: ast_idx; for JOBJ_XHR: status */
    s32 env_idx;        /* for JOBJ_FUNC: captured lexical env; for JOBJ_XHR: url str_ref */
};

struct js_prop {
    u32 key_ref;        /* string ref (or 0xC0000000 | array_index for fast array slots) */
    s32 next_prop;
    u32 key_hash;       /* FNV-1a hash of property/identifier key */
    u8  is_const;
    u8  pad[3];
    struct js_val val;
};

struct js_env {
    s32 parent_env;     /* -1 for global */
    s32 first_prop;     /* linked list of variable bindings in vm->props */
    u8  is_func_scope;
    u8  gc_mark;
    u16 pad;
};

/* Lexer Tokens */
enum {
    TOK_EOF = 0,
    TOK_IDENT, TOK_NUMBER, TOK_STRING, TOK_TMPL_STR,
    TOK_VAR, TOK_LET, TOK_CONST, TOK_FUNCTION, TOK_RETURN,
    TOK_IF, TOK_ELSE, TOK_FOR, TOK_WHILE, TOK_DO,
    TOK_BREAK, TOK_CONTINUE, TOK_SWITCH, TOK_CASE, TOK_DEFAULT,
    TOK_TRY, TOK_CATCH, TOK_FINALLY, TOK_THROW,
    TOK_TRUE, TOK_FALSE, TOK_NULL, TOK_UNDEFINED, TOK_THIS,
    TOK_NEW, TOK_TYPEOF, TOK_INSTANCEOF, TOK_IN, TOK_OF, TOK_DELETE, TOK_VOID,
    TOK_ASYNC, TOK_AWAIT,
    TOK_LPAREN, TOK_RPAREN, TOK_LBRACE, TOK_RBRACE, TOK_LBRACK, TOK_RBRACK,
    TOK_SEMI, TOK_COMMA, TOK_DOT, TOK_QDOT, TOK_SPREAD, TOK_COLON, TOK_QUESTION, TOK_ARROW,
    TOK_ASSIGN, TOK_ADD_ASSIGN, TOK_SUB_ASSIGN, TOK_MUL_ASSIGN, TOK_DIV_ASSIGN, TOK_MOD_ASSIGN,
    TOK_OR_ASSIGN, TOK_AND_ASSIGN, TOK_NULLISH_ASSIGN,
    TOK_INC, TOK_DEC,
    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_POW, TOK_SLASH, TOK_PERCENT,
    TOK_EQ, TOK_NEQ, TOK_SEQ, TOK_SNEQ, TOK_LT, TOK_LTE, TOK_GT, TOK_GTE,
    TOK_AND, TOK_OR, TOK_NULLISH, TOK_NOT,
    TOK_BIT_AND, TOK_BIT_OR, TOK_BIT_XOR, TOK_BIT_NOT, TOK_SHL, TOK_SHR, TOK_USHR
};

struct js_tok {
    u8  type;
    u8  had_newline;
    u16 len;
    u32 str_ref;        /* offset in code_pool */
};

/* AST Node Kinds */
enum {
    AST_NOP = 0,
    AST_PROGRAM,
    AST_BLOCK,
    AST_VAR_DECL,       /* a = init expr, b = next decl in chain, str_ref = var name, op = 0(var)/1(let)/2(const) */
    AST_IF,             /* a = cond, b = then_branch, c = else_branch */
    AST_WHILE,          /* a = cond, b = body, op = 1 if do..while */
    AST_FOR,            /* a = init, b = cond_and_step_pair, c = body */
    AST_FOR_ITER,       /* op = 0(of)/1(in), str_ref = loop var name, a = iterable, b = body */
    AST_SWITCH,         /* a = disc, b = first AST_CASE */
    AST_CASE,           /* a = test (-1 for default), b = body_block, c = next AST_CASE */
    AST_RETURN,         /* a = expr (-1 if bare return) */
    AST_BREAK,
    AST_CONTINUE,
    AST_THROW,          /* a = expr */
    AST_TRY,            /* a = try_block, b = catch_block, c = finally_block, str_ref = catch_param */
    AST_EXPR_STMT,      /* a = expr */
    AST_FUNC,           /* str_ref = optional name, a = first param AST_IDENT, b = body_block */
    AST_IDENT,          /* str_ref = name, b = next param (when used in param list), a = default_expr */
    AST_THIS,
    AST_LITERAL,        /* op = 0(undef), 1(null), 2(false), 3(true), 4(num in str_ref/extra), 5(str in str_ref) */
    AST_ARRAY,          /* a = first item expr (chained via next_item in AST_ARG) */
    AST_OBJECT,         /* a = first AST_PROP */
    AST_PROP,           /* str_ref = key (or a = computed key if op=1), b = val_expr, c = next AST_PROP */
    AST_MEMBER,         /* a = obj_expr, str_ref = prop_name, op = 1 if optional (?.) */
    AST_INDEX,          /* a = obj_expr, b = idx_expr, op = 1 if optional (?.) */
    AST_CALL,           /* a = callee, b = first AST_ARG, op = 1 if new, 2 if optional ?.() */
    AST_ARG,            /* a = expr, b = next AST_ARG, op = 1 if spread (...) */
    AST_UNARY,          /* op = token, a = operand, b = 1 if postfix */
    AST_BINARY,         /* op = token, a = left, b = right */
    AST_ASSIGN_OP,      /* op = token (=, +=, ...), a = lhs, b = rhs */
    AST_TERNARY         /* a = cond, b = true_expr, c = false_expr */
};

struct js_ast {
    u8  kind;
    u8  op;
    s16 c;
    s16 a;
    s16 b;
    u32 str_ref;        /* identifier / string ref, or low 32 bits of literal number */
    s32 num_hi;         /* high 32 bits of literal s64 number when AST_LITERAL(num) */
};

#define JS_MAX_TOKENS     49152
#define JS_MAX_AST        32768
#define JS_CODE_POOL_CAP  0x00140000u   /* 1.25 MB source/identifier pool */
#define JS_HEAP_STR_CAP   0x00180000u   /* 1.50 MB runtime string pool */
#define JS_MAX_OBJS       12288
#define JS_MAX_PROPS      40960
#define JS_MAX_ENVS       4096
#define JS_MAX_LISTENERS  768
#define JS_MAX_TIMERS     96
#define JS_MAX_STORAGE    96
#define JS_MAX_PATH_PTS   384
#define JS_INTERN_SLOTS   1024
#define JS_GLOBAL_SLOTS   256
#define JS_MAX_ARR_ELEMS  65536

struct js_listener {
    u8  used;
    u8  pad;
    s16 target_node;    /* >=0 DOM node, -1 document, -2 window */
    char type[24];
    struct js_val fn;
};

struct js_timer {
    u8  used;
    u8  is_interval;
    u16 id;
    u32 due_ms;
    u32 interval_ms;
    struct js_val fn;
};

struct js_kv_item {
    u8   used;
    char key[63];
    char val[256];
};

struct js_canvas_ctx2d {
    u16 fill_col;
    u16 stroke_col;
    u8  line_width;
    u8  font_px;
    u8  font_bold;
    u8  font_mono;
    s16 tx, ty;
    u16 saved_fill, saved_stroke;
    s16 saved_tx, saved_ty;
    int path_count;
    struct { s16 x, y; u8 move; } path[JS_MAX_PATH_PTS];
};

struct js_vm {
    u32 magic;
    struct dom_doc      *doc;
    struct layout_state *ls;
    int (*poll_fn)(void);
    void (*nav_fn)(void *ctx, const char *url);
    void *nav_ctx;

    int vp_w, vp_h;
    int scroll_x, scroll_y;
    int scroll_req_pending;
    int req_scroll_x, req_scroll_y;

    u32 rng_state;
    u32 last_tick_ms;
    s32 step_budget;
    s32 global_env;
    s32 location_obj;
    s32 listener_hwm;
    s32 timer_hwm;
    s32 arr_elem_used;
    u16 next_timer_id;
    u8  ctx2d_inited[CSS_MAX_CANVASES];
    int total_depth;
    char json_scratch[4096];

    /* Pool counters */
    u32 tok_count;
    u32 ast_count;
    u32 code_used;
    u32 heap_str_used;
    u32 func_gen;
    u32 obj_prop_gen;
    s32 obj_count;
    s32 prop_count;
    s32 env_count;

    /* Fast O(1) string interning & global binding hash tables */
    u32 intern_ht[JS_INTERN_SLOTS];
    u16 intern_len[JS_INTERN_SLOTS];
    s32 global_ht[JS_GLOBAL_SLOTS];

    /* Console & alert ring */
    int con_count;
    u8  con_levels[JS_CONSOLE_LINES];
    char con_lines[JS_CONSOLE_LINES][JS_CONSOLE_COLS];
    char alert_msg[192];

    struct js_canvas_ctx2d ctx2d[CSS_MAX_CANVASES];
    struct js_listener     listeners[JS_MAX_LISTENERS];
    struct js_timer        timers[JS_MAX_TIMERS];
    struct js_kv_item      storage[JS_MAX_STORAGE];

    struct js_tok  tokens[JS_MAX_TOKENS];
    struct js_ast  ast[JS_MAX_AST];
    struct js_obj  objs[JS_MAX_OBJS];
    struct js_prop props[JS_MAX_PROPS];
    struct js_env  envs[JS_MAX_ENVS];
    struct js_val  arr_elems[JS_MAX_ARR_ELEMS];
    char           code_pool[JS_CODE_POOL_CAP];
    char           heap_str[JS_HEAP_STR_CAP];
};

typedef char check_js_arena_fits[(sizeof(struct js_vm) <= JS_ARENA_SIZE) ? 1 : -1];

struct js_vm *js_vm_arena(void)
{
#ifdef WEB_HOST
    static struct js_vm *host_vm;
    if (!host_vm) host_vm = (struct js_vm *)calloc(1, sizeof(struct js_vm));
    return host_vm;
#else
    return (struct js_vm *)KSEG0(JS_ARENA_PHYS);
#endif
}

/* ---- String, Hash & Object Pool Helpers ---- */

static inline u32 js_hash_bytes(const char *s, int len)
{
    u32 h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h ^= (u8)s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static inline u32 js_hash_cstr(const char *s)
{
    u32 h = 2166136261u;
    if (s) {
        while (*s) {
            h ^= (u8)*s++;
            h *= 16777619u;
        }
    }
    return h ? h : 1u;
}

static u32 js_code_intern(struct js_vm *vm, const char *s, int len)
{
    if (!s || len <= 0) return 0;
    u32 h = js_hash_bytes(s, len);
    int ins_slot = -1;
    if (len <= 64) {
        int slot = (int)(h & (JS_INTERN_SLOTS - 1));
        for (int pr = 0; pr < 16; pr++) {
            u32 off = vm->intern_ht[slot];
            if (off == 0) {
                ins_slot = slot;
                break;
            }
            if (vm->intern_len[slot] == (u16)len &&
                *(const u32 *)(vm->code_pool + off - 4u) == h &&
                js_strncmp(vm->code_pool + off, s, len) == 0)
                return off;
            slot = (slot + 1) & (JS_INTERN_SLOTS - 1);
        }
    }
    u32 h_off = (vm->code_used + 3u) & ~3u;
    if (h_off + 4u + (u32)len + 1u >= JS_CODE_POOL_CAP) return 0;
    *(u32 *)(vm->code_pool + h_off) = h;
    u32 off = h_off + 4u;
    js_memcpy(vm->code_pool + off, s, (u32)len);
    vm->code_pool[off + len] = 0;
    vm->code_used = off + (u32)len + 1u;
    if (ins_slot >= 0) {
        vm->intern_ht[ins_slot] = off;
        vm->intern_len[ins_slot] = (u16)len;
    }
    return off;
}

static struct js_val js_mk_str(struct js_vm *vm, const char *s, int len)
{
    struct js_val v = {JV_STR, 0, 0, {0}};
    if (!s || len <= 0) {
        v.u.str_ref = 0;
        return v;
    }
    if (vm->heap_str_used + (u32)len + 1 >= JS_HEAP_STR_CAP) {
        /* Wrap runtime string ring cleanly if huge animation churns strings */
        vm->heap_str_used = 1;
    }
    u32 off = vm->heap_str_used;
    js_memcpy(vm->heap_str + off, s, (u32)len);
    vm->heap_str[off + len] = 0;
    vm->heap_str_used += (u32)len + 1;
    v.u.str_ref = 0x80000000u | off;
    return v;
}

static struct js_val js_mk_cstr(struct js_vm *vm, const char *s)
{
    return js_mk_str(vm, s, js_strlen(s));
}

static inline const char *js_get_str(const struct js_vm *vm, u32 ref)
{
    if (ref == 0) return "";
    if (ref & 0x80000000u) {
        u32 off = ref & 0x7FFFFFFFu;
        return (off < JS_HEAP_STR_CAP) ? (vm->heap_str + off) : "";
    }
    return (ref < JS_CODE_POOL_CAP) ? (vm->code_pool + ref) : "";
}

static inline u32 js_ref_hash(const struct js_vm *vm, u32 ref)
{
    if (ref >= 4u && !(ref & 0x80000000u) && ref < JS_CODE_POOL_CAP)
        return *(const u32 *)(vm->code_pool + ref - 4u);
    if (ref == 0) return 1u;
    return js_hash_cstr(js_get_str(vm, ref));
}

static void js_console_append(struct js_vm *vm, u8 level, const char *msg)
{
    if (!vm || !msg) return;
    int slot;
    if (vm->con_count < JS_CONSOLE_LINES) {
        slot = vm->con_count++;
    } else {
        for (int i = 1; i < JS_CONSOLE_LINES; i++) {
            vm->con_levels[i - 1] = vm->con_levels[i];
            js_memcpy(vm->con_lines[i - 1], vm->con_lines[i], JS_CONSOLE_COLS);
        }
        slot = JS_CONSOLE_LINES - 1;
    }
    vm->con_levels[slot] = level;
    int n = js_strlen(msg);
    if (n >= JS_CONSOLE_COLS) n = JS_CONSOLE_COLS - 1;
    js_memcpy(vm->con_lines[slot], msg, (u32)n);
    vm->con_lines[slot][n] = 0;
}

static s32 js_alloc_obj(struct js_vm *vm, u8 kind)
{
    if (vm->obj_count >= JS_MAX_OBJS) return -1;
    s32 idx = vm->obj_count++;
    struct js_obj *o = &vm->objs[idx];
    o->kind = kind;
    o->gc_mark = 0;
    o->pad = 0;
    o->first_prop = -1;
    /* For JOBJ_PLAIN / JOBJ_XHR, arr_len stores tail prop index (-1) to preserve ES6 insertion order */
    o->arr_len = (kind == JOBJ_PLAIN || kind == JOBJ_XHR) ? -1 : 0;
    o->env_idx = -1;
    return idx;
}

static s32 js_alloc_env(struct js_vm *vm, s32 parent, int is_func)
{
    if (vm->env_count >= JS_MAX_ENVS) return parent >= 0 ? parent : 0;
    s32 idx = vm->env_count++;
    vm->envs[idx].parent_env = parent;
    vm->envs[idx].first_prop = -1;
    vm->envs[idx].is_func_scope = (u8)is_func;
    vm->envs[idx].gc_mark = 0;
    return idx;
}

static void js_obj_link_prop(struct js_vm *vm, struct js_obj *o, s32 np)
{
    vm->obj_prop_gen++;
    if (o->kind == JOBJ_PLAIN || o->kind == JOBJ_XHR) {
        vm->props[np].next_prop = -1;
        if (o->arr_len >= 0) vm->props[o->arr_len].next_prop = np;
        else o->first_prop = np;
        o->arr_len = np;
    } else {
        vm->props[np].next_prop = o->first_prop;
        o->first_prop = np;
    }
}

static void js_obj_set_ref(struct js_vm *vm, s32 obj_idx, u32 kref, struct js_val val)
{
    if (obj_idx < 0 || obj_idx >= vm->obj_count || !kref) return;
    struct js_obj *o = &vm->objs[obj_idx];
    u32 khash = js_ref_hash(vm, kref);
    const char *key = 0;
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_ref == kref) {
            vm->props[p].val = val;
            return;
        }
        if (vm->props[p].key_hash == khash && (vm->props[p].key_ref & 0xC0000000u) != 0xC0000000u) {
            if (!key) key = js_get_str(vm, kref);
            if (js_strcmp(js_get_str(vm, vm->props[p].key_ref), key) == 0) {
                vm->props[p].val = val;
                return;
            }
        }
    }
    if (vm->prop_count >= JS_MAX_PROPS) return;
    s32 np = vm->prop_count++;
    vm->props[np].key_ref = kref;
    vm->props[np].key_hash = khash;
    vm->props[np].is_const = 0;
    vm->props[np].val = val;
    js_obj_link_prop(vm, o, np);
}

static struct js_val js_obj_get_ref(const struct js_vm *vm, s32 obj_idx, u32 kref, int *found)
{
    if (found) *found = 0;
    if (obj_idx < 0 || obj_idx >= vm->obj_count || !kref) return jv_undef();
    const struct js_obj *o = &vm->objs[obj_idx];
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_ref == kref) {
            if (found) *found = 1;
            return vm->props[p].val;
        }
    }
    u32 khash = js_ref_hash(vm, kref);
    const char *key = 0;
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_hash == khash && (vm->props[p].key_ref & 0xC0000000u) != 0xC0000000u) {
            if (!key) key = js_get_str(vm, kref);
            if (js_strcmp(js_get_str(vm, vm->props[p].key_ref), key) == 0) {
                if (found) *found = 1;
                return vm->props[p].val;
            }
        }
    }
    return jv_undef();
}

static void js_obj_set_key(struct js_vm *vm, s32 obj_idx, const char *key, struct js_val val)
{
    if (obj_idx < 0 || obj_idx >= vm->obj_count || !key) return;
    int klen = js_strlen(key);
    if (klen == 0) {
        struct js_obj *o = &vm->objs[obj_idx];
        for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
            if (vm->props[p].key_hash == 1u && js_get_str(vm, vm->props[p].key_ref)[0] == 0) {
                vm->props[p].val = val;
                return;
            }
        }
        if (vm->prop_count >= JS_MAX_PROPS) return;
        s32 np = vm->prop_count++;
        vm->props[np].key_ref = 0;
        vm->props[np].key_hash = 1u;
        vm->props[np].is_const = 0;
        vm->props[np].val = val;
        js_obj_link_prop(vm, o, np);
        return;
    }
    u32 kref = js_code_intern(vm, key, klen);
    if (kref) {
        js_obj_set_ref(vm, obj_idx, kref, val);
        return;
    }
    u32 khash = js_hash_bytes(key, klen);
    struct js_obj *o = &vm->objs[obj_idx];
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_hash == khash && (vm->props[p].key_ref & 0xC0000000u) != 0xC0000000u &&
            js_strcmp(js_get_str(vm, vm->props[p].key_ref), key) == 0) {
            vm->props[p].val = val;
            return;
        }
    }
    if (vm->prop_count >= JS_MAX_PROPS) return;
    kref = js_mk_str(vm, key, klen).u.str_ref;
    s32 np = vm->prop_count++;
    vm->props[np].key_ref = kref;
    vm->props[np].key_hash = khash;
    vm->props[np].is_const = 0;
    vm->props[np].val = val;
    js_obj_link_prop(vm, o, np);
}

static struct js_val js_obj_get_key(const struct js_vm *vm, s32 obj_idx, const char *key, int *found)
{
    if (found) *found = 0;
    if (obj_idx < 0 || obj_idx >= vm->obj_count || !key) return jv_undef();
    u32 khash = js_hash_cstr(key);
    const struct js_obj *o = &vm->objs[obj_idx];
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_hash == khash && (vm->props[p].key_ref & 0xC0000000u) != 0xC0000000u &&
            js_strcmp(js_get_str(vm, vm->props[p].key_ref), key) == 0) {
            if (found) *found = 1;
            return vm->props[p].val;
        }
    }
    return jv_undef();
}

static void js_arr_set_idx(struct js_vm *vm, s32 obj_idx, s32 arr_i, struct js_val val)
{
    if (obj_idx < 0 || obj_idx >= vm->obj_count || arr_i < 0 || arr_i > 100000) return;
    struct js_obj *o = &vm->objs[obj_idx];
    if (o->kind == JOBJ_ARRAY && arr_i < 16384) {
        if (o->env_idx >= 0 && arr_i < (s32)o->pad) {
            vm->arr_elems[o->env_idx + arr_i] = val;
            if (arr_i >= o->arr_len) o->arr_len = arr_i + 1;
            return;
        }
        s32 old_cap = (s32)o->pad;
        s32 new_cap = old_cap ? old_cap * 2 : 8;
        while (new_cap <= arr_i) new_cap *= 2;
        if (new_cap > 16384) new_cap = 16384;
        if (o->env_idx >= 0 && o->env_idx + old_cap == vm->arr_elem_used &&
            o->env_idx + new_cap <= JS_MAX_ARR_ELEMS) {
            js_memset(&vm->arr_elems[o->env_idx + old_cap], 0, (u32)(new_cap - old_cap) * sizeof(struct js_val));
            vm->arr_elem_used = o->env_idx + new_cap;
            o->pad = (u16)new_cap;
            vm->arr_elems[o->env_idx + arr_i] = val;
            if (arr_i >= o->arr_len) o->arr_len = arr_i + 1;
            return;
        }
        if (vm->arr_elem_used + new_cap <= JS_MAX_ARR_ELEMS) {
            s32 nb = vm->arr_elem_used;
            vm->arr_elem_used += new_cap;
            s32 copy_n = o->arr_len < old_cap ? o->arr_len : old_cap;
            if (o->env_idx >= 0 && copy_n > 0)
                js_memcpy(&vm->arr_elems[nb], &vm->arr_elems[o->env_idx], (u32)copy_n * sizeof(struct js_val));
            else
                copy_n = 0;
            js_memset(&vm->arr_elems[nb + copy_n], 0, (u32)(new_cap - copy_n) * sizeof(struct js_val));
            o->env_idx = nb;
            o->pad = (u16)new_cap;
            vm->arr_elems[nb + arr_i] = val;
            if (arr_i >= o->arr_len) o->arr_len = arr_i + 1;
            return;
        }
    }
    u32 tag = 0xC0000000u | (u32)arr_i;
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_ref == tag) {
            vm->props[p].val = val;
            if (arr_i >= o->arr_len) o->arr_len = arr_i + 1;
            return;
        }
    }
    if (vm->prop_count >= JS_MAX_PROPS) return;
    vm->obj_prop_gen++;
    s32 np = vm->prop_count++;
    vm->props[np].key_ref = tag;
    vm->props[np].key_hash = 0;
    vm->props[np].is_const = 0;
    vm->props[np].val = val;
    vm->props[np].next_prop = o->first_prop;
    o->first_prop = np;
    if (arr_i >= o->arr_len) o->arr_len = arr_i + 1;
}

static inline struct js_val js_arr_get_idx(const struct js_vm *vm, s32 obj_idx, s32 arr_i)
{
    if (obj_idx < 0 || obj_idx >= vm->obj_count || arr_i < 0) return jv_undef();
    const struct js_obj *o = &vm->objs[obj_idx];
    if (arr_i >= o->arr_len) return jv_undef();
    if (o->kind == JOBJ_ARRAY && o->env_idx >= 0 && arr_i < (s32)o->pad)
        return vm->arr_elems[o->env_idx + arr_i];
    u32 tag = 0xC0000000u | (u32)arr_i;
    for (s32 p = o->first_prop; p >= 0; p = vm->props[p].next_prop) {
        if (vm->props[p].key_ref == tag) return vm->props[p].val;
    }
    return jv_undef();
}

static void global_ht_put(struct js_vm *vm, s32 prop_idx)
{
    u32 h = vm->props[prop_idx].key_hash;
    int slot = (int)(h & (JS_GLOBAL_SLOTS - 1));
    for (int pr = 0; pr < JS_GLOBAL_SLOTS; pr++) {
        if (vm->global_ht[slot] < 0 || vm->global_ht[slot] == prop_idx) {
            vm->global_ht[slot] = prop_idx;
            return;
        }
        slot = (slot + 1) & (JS_GLOBAL_SLOTS - 1);
    }
}

static s32 global_ht_find(const struct js_vm *vm, u32 name_ref, u32 khash, const char *name)
{
    int slot = (int)(khash & (JS_GLOBAL_SLOTS - 1));
    for (int pr = 0; pr < JS_GLOBAL_SLOTS; pr++) {
        s32 p = vm->global_ht[slot];
        if (p < 0) return -1;
        if (name_ref && vm->props[p].key_ref == name_ref)
            return p;
        if (vm->props[p].key_hash == khash) {
            if (!name) name = js_get_str(vm, name_ref);
            if (js_strcmp(js_get_str(vm, vm->props[p].key_ref), name) == 0)
                return p;
        }
        slot = (slot + 1) & (JS_GLOBAL_SLOTS - 1);
    }
    return -1;
}

/* Lexical Environment variable define / lookup / assign */
static void js_env_define(struct js_vm *vm, s32 env_idx, u32 name_ref, struct js_val val, int is_var, int is_const)
{
    if (env_idx < 0 || env_idx >= vm->env_count || !name_ref) return;
    if (is_var) {
        while (vm->envs[env_idx].parent_env >= 0 && !vm->envs[env_idx].is_func_scope)
            env_idx = vm->envs[env_idx].parent_env;
    }
    u32 khash = js_ref_hash(vm, name_ref);
    if (env_idx == vm->global_env) {
        s32 gp = global_ht_find(vm, name_ref, khash, 0);
        if (gp >= 0) {
            vm->props[gp].val = val;
            vm->props[gp].is_const = (u8)is_const;
            return;
        }
    } else {
        const char *name = 0;
        for (s32 p = vm->envs[env_idx].first_prop; p >= 0; p = vm->props[p].next_prop) {
            if (vm->props[p].key_ref == name_ref) {
                vm->props[p].val = val;
                vm->props[p].is_const = (u8)is_const;
                return;
            }
            if (vm->props[p].key_hash == khash) {
                if (!name) name = js_get_str(vm, name_ref);
                if (js_strcmp(js_get_str(vm, vm->props[p].key_ref), name) == 0) {
                    vm->props[p].val = val;
                    vm->props[p].is_const = (u8)is_const;
                    return;
                }
            }
        }
    }
    if (vm->prop_count >= JS_MAX_PROPS) return;
    s32 np = vm->prop_count++;
    vm->props[np].key_ref = name_ref;
    vm->props[np].key_hash = khash;
    vm->props[np].is_const = (u8)is_const;
    vm->props[np].val = val;
    vm->props[np].next_prop = vm->envs[env_idx].first_prop;
    vm->envs[env_idx].first_prop = np;
    if (env_idx == vm->global_env) {
        global_ht_put(vm, np);
        vm->obj_prop_gen++;
    }
}

static int js_env_get_ref(const struct js_vm *vm, s32 env_idx, u32 name_ref, struct js_val *out)
{
    if (!name_ref) return 0;
    for (s32 e = env_idx; e >= 0; e = vm->envs[e].parent_env) {
        if (e == vm->global_env) {
            s32 gp = global_ht_find(vm, name_ref, js_ref_hash(vm, name_ref), 0);
            if (gp >= 0) {
                *out = vm->props[gp].val;
                return 1;
            }
            return 0;
        }
        for (s32 p = vm->envs[e].first_prop; p >= 0; p = vm->props[p].next_prop) {
            if (vm->props[p].key_ref == name_ref) {
                *out = vm->props[p].val;
                return 1;
            }
        }
    }
    return 0;
}

static int js_env_get(const struct js_vm *vm, s32 env_idx, const char *name, struct js_val *out)
{
    u32 khash = js_hash_cstr(name);
    for (s32 e = env_idx; e >= 0; e = vm->envs[e].parent_env) {
        if (e == vm->global_env) {
            s32 gp = global_ht_find(vm, 0, khash, name);
            if (gp >= 0) {
                *out = vm->props[gp].val;
                return 1;
            }
            return 0;
        }
        for (s32 p = vm->envs[e].first_prop; p >= 0; p = vm->props[p].next_prop) {
            if (vm->props[p].key_hash == khash && js_strcmp(js_get_str(vm, vm->props[p].key_ref), name) == 0) {
                *out = vm->props[p].val;
                return 1;
            }
        }
    }
    return 0;
}

static int js_env_set(struct js_vm *vm, s32 env_idx, u32 name_ref, struct js_val val)
{
    for (s32 e = env_idx; e >= 0; e = vm->envs[e].parent_env) {
        if (e == vm->global_env) {
            s32 gp = global_ht_find(vm, name_ref, js_ref_hash(vm, name_ref), 0);
            if (gp >= 0) {
                if (!vm->props[gp].is_const) vm->props[gp].val = val;
                return 1;
            }
            break;
        }
        for (s32 p = vm->envs[e].first_prop; p >= 0; p = vm->props[p].next_prop) {
            if (vm->props[p].key_ref == name_ref) {
                if (!vm->props[p].is_const) vm->props[p].val = val;
                return 1;
            }
        }
    }
    /* Implicit global assignment in sloppy JS */
    js_env_define(vm, vm->global_env, name_ref, val, 1, 0);
    return 1;
}

/* ---- JavaScript Lexer ---- */

static int hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static u8 match_keyword(const char *s, int len)
{
    switch (len) {
    case 2:
        if (s[0] == 'i' && s[1] == 'f') return TOK_IF;
        if (s[0] == 'i' && s[1] == 'n') return TOK_IN;
        if (s[0] == 'o' && s[1] == 'f') return TOK_OF;
        if (s[0] == 'd' && s[1] == 'o') return TOK_DO;
        break;
    case 3:
        if (s[0] == 'v' && s[1] == 'a' && s[2] == 'r') return TOK_VAR;
        if (s[0] == 'l' && s[1] == 'e' && s[2] == 't') return TOK_LET;
        if (s[0] == 'f' && s[1] == 'o' && s[2] == 'r') return TOK_FOR;
        if (s[0] == 't' && s[1] == 'r' && s[2] == 'y') return TOK_TRY;
        if (s[0] == 'n' && s[1] == 'e' && s[2] == 'w') return TOK_NEW;
        break;
    case 4:
        if (s[0] == 'e' && js_strncmp(s, "else", 4) == 0) return TOK_ELSE;
        if (s[0] == 'c' && js_strncmp(s, "case", 4) == 0) return TOK_CASE;
        if (s[0] == 't') {
            if (js_strncmp(s, "true", 4) == 0) return TOK_TRUE;
            if (js_strncmp(s, "this", 4) == 0) return TOK_THIS;
        }
        if (s[0] == 'n' && js_strncmp(s, "null", 4) == 0) return TOK_NULL;
        if (s[0] == 'v' && js_strncmp(s, "void", 4) == 0) return TOK_VOID;
        break;
    case 5:
        switch (s[0]) {
        case 'c':
            if (js_strncmp(s, "const", 5) == 0) return TOK_CONST;
            if (js_strncmp(s, "catch", 5) == 0) return TOK_CATCH;
            break;
        case 'w': if (js_strncmp(s, "while", 5) == 0) return TOK_WHILE; break;
        case 'b': if (js_strncmp(s, "break", 5) == 0) return TOK_BREAK; break;
        case 't': if (js_strncmp(s, "throw", 5) == 0) return TOK_THROW; break;
        case 'f': if (js_strncmp(s, "false", 5) == 0) return TOK_FALSE; break;
        case 'a':
            if (js_strncmp(s, "async", 5) == 0) return TOK_ASYNC;
            if (js_strncmp(s, "await", 5) == 0) return TOK_AWAIT;
            break;
        }
        break;
    case 6:
        if (s[0] == 'r' && js_strncmp(s, "return", 6) == 0) return TOK_RETURN;
        if (s[0] == 's' && js_strncmp(s, "switch", 6) == 0) return TOK_SWITCH;
        if (s[0] == 't' && js_strncmp(s, "typeof", 6) == 0) return TOK_TYPEOF;
        if (s[0] == 'd' && js_strncmp(s, "delete", 6) == 0) return TOK_DELETE;
        break;
    case 7:
        if (s[0] == 'd' && js_strncmp(s, "default", 7) == 0) return TOK_DEFAULT;
        if (s[0] == 'f' && js_strncmp(s, "finally", 7) == 0) return TOK_FINALLY;
        break;
    case 8:
        if (s[0] == 'f' && js_strncmp(s, "function", 8) == 0) return TOK_FUNCTION;
        if (s[0] == 'c' && js_strncmp(s, "continue", 8) == 0) return TOK_CONTINUE;
        break;
    case 9:
        if (s[0] == 'u' && js_strncmp(s, "undefined", 9) == 0) return TOK_UNDEFINED;
        break;
    case 10:
        if (s[0] == 'i' && js_strncmp(s, "instanceof", 10) == 0) return TOK_INSTANCEOF;
        break;
    }
    return TOK_IDENT;
}

static u32 js_tokenize(struct js_vm *vm, const char *src, u32 len, u32 *out_end)
{
    u32 start_tok = vm->tok_count;
    u32 i = 0;
    u8 nl = 0;

    while (i < len && vm->tok_count + 2 < JS_MAX_TOKENS) {
        char c = src[i];
        if (c == '\n' || c == '\r') { nl = 1; i++; continue; }
        if (js_isspace((u8)c)) { i++; continue; }

        /* Line comments, block comments, and legacy HTML comments */
        if (c == '/' && i + 1 < len && src[i + 1] == '/') {
            i += 2;
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (c == '/' && i + 1 < len && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') nl = 1;
                i++;
            }
            i = (i + 1 < len) ? i + 2 : len;
            continue;
        }
        if (c == '<' && i + 3 < len && src[i + 1] == '!' && src[i + 2] == '-' && src[i + 3] == '-') {
            i += 4;
            while (i < len && src[i] != '\n') i++;
            continue;
        }

        struct js_tok *tk = &vm->tokens[vm->tok_count++];
        tk->had_newline = nl;
        tk->len = 0;
        tk->str_ref = 0;
        nl = 0;

        /* String or Template Literal */
        if (c == '"' || c == '\'' || c == '`') {
            char q = c;
            i++;
            u32 h_off = (vm->code_used + 3u) & ~3u;
            u32 buf_start = (h_off + 6u < JS_CODE_POOL_CAP) ? (h_off + 4u) : vm->code_used;
            if (buf_start > vm->code_used) vm->code_used = buf_start;
            while (i < len && src[i] != q) {
                char ch = src[i++];
                if (ch == '\\' && i < len) {
                    char esc = src[i++];
                    switch (esc) {
                    case 'n': ch = '\n'; break;
                    case 'r': ch = '\r'; break;
                    case 't': ch = '\t'; break;
                    case '0': ch = 0; break;
                    case 'x':
                        if (i + 1 < len && hex_val(src[i]) >= 0 && hex_val(src[i + 1]) >= 0) {
                            ch = (char)((hex_val(src[i]) << 4) | hex_val(src[i + 1]));
                            i += 2;
                        }
                        break;
                    case 'u':
                        if (i + 3 < len && hex_val(src[i]) >= 0 && hex_val(src[i + 1]) >= 0 &&
                            hex_val(src[i + 2]) >= 0 && hex_val(src[i + 3]) >= 0) {
                            u32 cp = ((u32)hex_val(src[i]) << 12) | ((u32)hex_val(src[i + 1]) << 8) |
                                     ((u32)hex_val(src[i + 2]) << 4) | (u32)hex_val(src[i + 3]);
                            i += 4;
                            if (cp < 0x80) ch = (char)cp;
                            else if (cp < 0x800 && vm->code_used + 3 < JS_CODE_POOL_CAP) {
                                vm->code_pool[vm->code_used++] = (char)(0xC0 | (cp >> 6));
                                ch = (char)(0x80 | (cp & 0x3F));
                            } else if (vm->code_used + 4 < JS_CODE_POOL_CAP) {
                                vm->code_pool[vm->code_used++] = (char)(0xE0 | (cp >> 12));
                                vm->code_pool[vm->code_used++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                                ch = (char)(0x80 | (cp & 0x3F));
                            }
                        }
                        break;
                    default: ch = esc; break;
                    }
                }
                if (vm->code_used + 2 < JS_CODE_POOL_CAP)
                    vm->code_pool[vm->code_used++] = ch;
            }
            if (i < len && src[i] == q) i++;
            if (vm->code_used + 1 < JS_CODE_POOL_CAP) {
                int slen = (int)(vm->code_used - buf_start);
                vm->code_pool[vm->code_used++] = 0;
                if (buf_start >= 4u)
                    *(u32 *)(vm->code_pool + buf_start - 4u) = js_hash_bytes(vm->code_pool + buf_start, slen);
                tk->str_ref = buf_start;
                tk->len = (u16)slen;
            }
            tk->type = (q == '`') ? TOK_TMPL_STR : TOK_STRING;
            continue;
        }

        /* Regex literal `/pattern/flags` when preceded by operator/punctuation: treat safely as string so parser never trips! */
        if (c == '/' && vm->tok_count >= start_tok + 2) {
            u8 prev = vm->tokens[vm->tok_count - 2].type;
            if (prev != TOK_IDENT && prev != TOK_NUMBER && prev != TOK_STRING &&
                prev != TOK_RPAREN && prev != TOK_RBRACK && prev != TOK_INC && prev != TOK_DEC &&
                prev != TOK_TRUE && prev != TOK_FALSE && prev != TOK_THIS) {
                u32 rs = i + 1, re = rs;
                int in_cls = 0, valid_re = 0;
                while (re < len && src[re] != '\n') {
                    if (src[re] == '\\' && re + 1 < len) { re += 2; continue; }
                    if (src[re] == '[') in_cls = 1;
                    else if (src[re] == ']') in_cls = 0;
                    else if (src[re] == '/' && !in_cls) { valid_re = 1; break; }
                    re++;
                }
                if (valid_re && re > rs) {
                    tk->type = TOK_STRING;
                    tk->str_ref = js_code_intern(vm, src + rs, (int)(re - rs));
                    tk->len = (u16)(re - rs);
                    i = re + 1;
                    while (i < len && js_isalpha((u8)src[i])) i++; /* skip flags g/i/m */
                    continue;
                }
            }
        }

        /* Numeric literal */
        if (js_isdigit((u8)c) || (c == '.' && i + 1 < len && js_isdigit((u8)src[i + 1]))) {
            u32 ns = i;
            if (c == '0' && i + 1 < len && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < len && (hex_val(src[i]) >= 0 || src[i] == '_')) i++;
            } else {
                while (i < len && (js_isdigit((u8)src[i]) || src[i] == '_')) i++;
                if (i < len && src[i] == '.') {
                    i++;
                    while (i < len && js_isdigit((u8)src[i])) i++;
                }
                if (i < len && (src[i] == 'e' || src[i] == 'E')) {
                    i++;
                    if (i < len && (src[i] == '+' || src[i] == '-')) i++;
                    while (i < len && js_isdigit((u8)src[i])) i++;
                }
            }
            tk->type = TOK_NUMBER;
            tk->str_ref = js_code_intern(vm, src + ns, (int)(i - ns));
            tk->len = (u16)(i - ns);
            continue;
        }

        /* Identifier or Keyword */
        if (js_isalpha((u8)c)) {
            u32 is = i;
            while (i < len && js_isalnum((u8)src[i])) i++;
            int ilen = (int)(i - is);
            tk->type = match_keyword(src + is, ilen);
            tk->str_ref = js_code_intern(vm, src + is, ilen);
            tk->len = (u16)ilen;
            continue;
        }

        /* Operators & Punctuation */
        char c2 = (i + 1 < len) ? src[i + 1] : 0;
        char c3 = (i + 2 < len) ? src[i + 2] : 0;
        char c4 = (i + 3 < len) ? src[i + 3] : 0;

        if (c == '=' && c2 == '=' && c3 == '=') { tk->type = TOK_SEQ; i += 3; continue; }
        if (c == '!' && c2 == '=' && c3 == '=') { tk->type = TOK_SNEQ; i += 3; continue; }
        if (c == '>' && c2 == '>' && c3 == '>') { tk->type = TOK_USHR; i += (c4 == '=' ? 4 : 3); continue; }
        if (c == '.' && c2 == '.' && c3 == '.') { tk->type = TOK_SPREAD; i += 3; continue; }
        if (c == '?' && c2 == '?' && c3 == '=') { tk->type = TOK_NULLISH_ASSIGN; i += 3; continue; }
        if (c == '|' && c2 == '|' && c3 == '=') { tk->type = TOK_OR_ASSIGN; i += 3; continue; }
        if (c == '&' && c2 == '&' && c3 == '=') { tk->type = TOK_AND_ASSIGN; i += 3; continue; }

        if (c == '=' && c2 == '>') { tk->type = TOK_ARROW; i += 2; continue; }
        if (c == '=' && c2 == '=') { tk->type = TOK_EQ; i += 2; continue; }
        if (c == '!' && c2 == '=') { tk->type = TOK_NEQ; i += 2; continue; }
        if (c == '<' && c2 == '=') { tk->type = TOK_LTE; i += 2; continue; }
        if (c == '>' && c2 == '=') { tk->type = TOK_GTE; i += 2; continue; }
        if (c == '<' && c2 == '<') { tk->type = TOK_SHL; i += 2; continue; }
        if (c == '>' && c2 == '>') { tk->type = TOK_SHR; i += 2; continue; }
        if (c == '&' && c2 == '&') { tk->type = TOK_AND; i += 2; continue; }
        if (c == '|' && c2 == '|') { tk->type = TOK_OR; i += 2; continue; }
        if (c == '?' && c2 == '?') { tk->type = TOK_NULLISH; i += 2; continue; }
        if (c == '?' && c2 == '.') { tk->type = TOK_QDOT; i += 2; continue; }
        if (c == '+' && c2 == '+') { tk->type = TOK_INC; i += 2; continue; }
        if (c == '-' && c2 == '-') { tk->type = TOK_DEC; i += 2; continue; }
        if (c == '*' && c2 == '*') { tk->type = TOK_POW; i += 2; continue; }
        if (c == '+' && c2 == '=') { tk->type = TOK_ADD_ASSIGN; i += 2; continue; }
        if (c == '-' && c2 == '=') { tk->type = TOK_SUB_ASSIGN; i += 2; continue; }
        if (c == '*' && c2 == '=') { tk->type = TOK_MUL_ASSIGN; i += 2; continue; }
        if (c == '/' && c2 == '=') { tk->type = TOK_DIV_ASSIGN; i += 2; continue; }
        if (c == '%' && c2 == '=') { tk->type = TOK_MOD_ASSIGN; i += 2; continue; }

        i++;
        switch (c) {
        case '(': tk->type = TOK_LPAREN; break;
        case ')': tk->type = TOK_RPAREN; break;
        case '{': tk->type = TOK_LBRACE; break;
        case '}': tk->type = TOK_RBRACE; break;
        case '[': tk->type = TOK_LBRACK; break;
        case ']': tk->type = TOK_RBRACK; break;
        case ';': tk->type = TOK_SEMI; break;
        case ',': tk->type = TOK_COMMA; break;
        case '.': tk->type = TOK_DOT; break;
        case ':': tk->type = TOK_COLON; break;
        case '?': tk->type = TOK_QUESTION; break;
        case '=': tk->type = TOK_ASSIGN; break;
        case '+': tk->type = TOK_PLUS; break;
        case '-': tk->type = TOK_MINUS; break;
        case '*': tk->type = TOK_STAR; break;
        case '/': tk->type = TOK_SLASH; break;
        case '%': tk->type = TOK_PERCENT; break;
        case '<': tk->type = TOK_LT; break;
        case '>': tk->type = TOK_GT; break;
        case '!': tk->type = TOK_NOT; break;
        case '&': tk->type = TOK_BIT_AND; break;
        case '|': tk->type = TOK_BIT_OR; break;
        case '^': tk->type = TOK_BIT_XOR; break;
        case '~': tk->type = TOK_BIT_NOT; break;
        default:  vm->tok_count--; break; /* ignore stray byte */
        }
    }

    struct js_tok *eof = &vm->tokens[vm->tok_count++];
    eof->type = TOK_EOF;
    eof->had_newline = 1;
    eof->len = 0;
    eof->str_ref = 0;
    *out_end = vm->tok_count;
    return start_tok;
}

/* ---- Recursive-Descent JavaScript Parser ---- */

struct js_parser {
    struct js_vm *vm;
    u32 pos;
    u32 end;
    int err;
};

static s16 alloc_ast(struct js_parser *p, u8 kind)
{
    if (p->err || p->vm->ast_count >= JS_MAX_AST) {
        p->err = 1;
        return -1;
    }
    s16 idx = (s16)p->vm->ast_count++;
    struct js_ast *n = &p->vm->ast[idx];
    n->kind = kind;
    n->op = 0;
    n->a = -1;
    n->b = -1;
    n->c = -1;
    n->str_ref = 0;
    n->num_hi = 0;
    return idx;
}

static inline const struct js_tok *peek_tok(const struct js_parser *p)
{
    return (p->pos < p->end) ? &p->vm->tokens[p->pos] : &p->vm->tokens[p->end - 1];
}

static inline const struct js_tok *next_tok(struct js_parser *p)
{
    const struct js_tok *t = peek_tok(p);
    if (p->pos + 1 < p->end) p->pos++;
    return t;
}

static int accept_tok(struct js_parser *p, u8 type)
{
    if (peek_tok(p)->type == type) { next_tok(p); return 1; }
    return 0;
}

static void consume_semi(struct js_parser *p)
{
    if (peek_tok(p)->type == TOK_SEMI) next_tok(p);
}

static s16 parse_stmt(struct js_parser *p);
static s16 parse_expr(struct js_parser *p);
static s16 parse_assign(struct js_parser *p);

/* Shared ES6 array `[a, b = 1, ...rest]` and object `{ x, y: z = 5 }` binding pattern parsers */
static s16 parse_array_pat(struct js_parser *p)
{
    s16 pf = -1, pl = -1;
    while (!p->err && peek_tok(p)->type != TOK_RBRACK && peek_tok(p)->type != TOK_EOF) {
        s16 pn = alloc_ast(p, AST_IDENT);
        if (pn < 0) break;
        if (peek_tok(p)->type != TOK_COMMA) {
            int is_rest = accept_tok(p, TOK_SPREAD);
            const struct js_tok *pt = next_tok(p);
            p->vm->ast[pn].op = (u8)is_rest;
            p->vm->ast[pn].str_ref = pt->str_ref;
            if (accept_tok(p, TOK_ASSIGN)) p->vm->ast[pn].a = parse_assign(p);
        }
        if (pf < 0) pf = pn; else p->vm->ast[pl].b = pn;
        pl = pn;
        if (!accept_tok(p, TOK_COMMA)) break;
    }
    accept_tok(p, TOK_RBRACK);
    return pf;
}

static s16 parse_obj_pat(struct js_parser *p)
{
    s16 pf = -1, pl = -1;
    while (!p->err && peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
        const struct js_tok *kt = next_tok(p);
        s16 pr = alloc_ast(p, AST_PROP);
        if (pr < 0) break;
        p->vm->ast[pr].str_ref = kt->str_ref;
        u32 target_ref = kt->str_ref;
        if (accept_tok(p, TOK_COLON)) target_ref = next_tok(p)->str_ref;
        p->vm->ast[pr].num_hi = (s32)target_ref;
        if (accept_tok(p, TOK_ASSIGN)) p->vm->ast[pr].a = parse_assign(p);
        if (pf < 0) pf = pr; else p->vm->ast[pl].c = pr;
        pl = pr;
        if (!accept_tok(p, TOK_COMMA)) break;
    }
    accept_tok(p, TOK_RBRACE);
    return pf;
}

static s16 parse_param_list(struct js_parser *p)
{
    accept_tok(p, TOK_LPAREN);
    s16 first = -1, last = -1;
    while (!p->err && peek_tok(p)->type != TOK_RPAREN && peek_tok(p)->type != TOK_EOF) {
        s16 pn = alloc_ast(p, AST_IDENT);
        if (pn < 0) break;
        if (accept_tok(p, TOK_LBRACK)) {
            p->vm->ast[pn].op = 4;
            p->vm->ast[pn].c = parse_array_pat(p);
        } else if (accept_tok(p, TOK_LBRACE)) {
            p->vm->ast[pn].op = 8;
            p->vm->ast[pn].c = parse_obj_pat(p);
        } else {
            int is_rest = accept_tok(p, TOK_SPREAD);
            const struct js_tok *pt = next_tok(p);
            p->vm->ast[pn].op = (u8)is_rest;
            p->vm->ast[pn].str_ref = pt->str_ref;
        }
        if (accept_tok(p, TOK_ASSIGN)) p->vm->ast[pn].a = parse_assign(p);
        if (first < 0) first = pn;
        else p->vm->ast[last].b = pn;
        last = pn;
        if (!accept_tok(p, TOK_COMMA)) break;
    }
    accept_tok(p, TOK_RPAREN);
    return first;
}

static s16 parse_func_common(struct js_parser *p, u32 name_ref)
{
    s16 fn = alloc_ast(p, AST_FUNC);
    if (fn < 0) return -1;
    p->vm->ast[fn].str_ref = name_ref;
    p->vm->ast[fn].a = parse_param_list(p);
    p->vm->ast[fn].b = parse_stmt(p);
    return fn;
}

/* Check if `(a, b) =>` arrow function starts at current LPAREN */
static int is_arrow_at_lparen(const struct js_parser *p)
{
    u32 k = p->pos;
    if (p->vm->tokens[k].type != TOK_LPAREN) return 0;
    int depth = 1;
    k++;
    while (k < p->end && depth > 0) {
        u8 t = p->vm->tokens[k].type;
        if (t == TOK_LPAREN) depth++;
        else if (t == TOK_RPAREN) depth--;
        k++;
    }
    return (k < p->end && p->vm->tokens[k].type == TOK_ARROW);
}

static s16 parse_arrow_func(struct js_parser *p, int single_ident)
{
    s16 fn = alloc_ast(p, AST_FUNC);
    if (fn < 0) return -1;
    if (single_ident) {
        const struct js_tok *id = next_tok(p);
        s16 pn = alloc_ast(p, AST_IDENT);
        if (pn >= 0) p->vm->ast[pn].str_ref = id->str_ref;
        p->vm->ast[fn].a = pn;
    } else {
        p->vm->ast[fn].a = parse_param_list(p);
    }
    accept_tok(p, TOK_ARROW);
    if (peek_tok(p)->type == TOK_LBRACE) {
        p->vm->ast[fn].b = parse_stmt(p);
    } else {
        s16 ret = alloc_ast(p, AST_RETURN);
        s16 ex = parse_assign(p);
        if (ret >= 0) p->vm->ast[ret].a = ex;
        p->vm->ast[fn].b = ret;
    }
    return fn;
}

static s16 parse_primary(struct js_parser *p)
{
    const struct js_tok *t = peek_tok(p);
    if (t->type == TOK_ASYNC) { next_tok(p); t = peek_tok(p); }

    if (t->type == TOK_IDENT && p->pos + 1 < p->end && p->vm->tokens[p->pos + 1].type == TOK_ARROW) {
        return parse_arrow_func(p, 1);
    }
    if (t->type == TOK_LPAREN && is_arrow_at_lparen(p)) {
        return parse_arrow_func(p, 0);
    }

    switch (t->type) {
    case TOK_UNDEFINED: next_tok(p); { s16 n = alloc_ast(p, AST_LITERAL); if (n >= 0) p->vm->ast[n].op = 0; return n; }
    case TOK_NULL:      next_tok(p); { s16 n = alloc_ast(p, AST_LITERAL); if (n >= 0) p->vm->ast[n].op = 1; return n; }
    case TOK_FALSE:     next_tok(p); { s16 n = alloc_ast(p, AST_LITERAL); if (n >= 0) p->vm->ast[n].op = 2; return n; }
    case TOK_TRUE:      next_tok(p); { s16 n = alloc_ast(p, AST_LITERAL); if (n >= 0) p->vm->ast[n].op = 3; return n; }
    case TOK_THIS:      next_tok(p); return alloc_ast(p, AST_THIS);
    case TOK_NUMBER: {
        next_tok(p);
        s16 n = alloc_ast(p, AST_LITERAL);
        if (n >= 0) {
            const char *ns = js_get_str(p->vm, t->str_ref);
            int ok = 0;
            s64 fp = js_parse_num_str(ns, js_strlen(ns), 0, &ok);
            p->vm->ast[n].op = 4;
            p->vm->ast[n].str_ref = (u32)((u64)fp & 0xFFFFFFFFULL);
            p->vm->ast[n].num_hi  = (s32)((u64)fp >> 32);
        }
        return n;
    }
    case TOK_STRING:
    case TOK_TMPL_STR: {
        next_tok(p);
        s16 n = alloc_ast(p, AST_LITERAL);
        if (n >= 0) {
            p->vm->ast[n].op = (t->type == TOK_TMPL_STR) ? 6 : 5;
            p->vm->ast[n].str_ref = t->str_ref;
        }
        return n;
    }
    case TOK_IDENT: {
        next_tok(p);
        s16 n = alloc_ast(p, AST_IDENT);
        if (n >= 0) p->vm->ast[n].str_ref = t->str_ref;
        return n;
    }
    case TOK_FUNCTION: {
        next_tok(p);
        u32 fname = 0;
        if (peek_tok(p)->type == TOK_IDENT) fname = next_tok(p)->str_ref;
        return parse_func_common(p, fname);
    }
    case TOK_LPAREN: {
        next_tok(p);
        s16 e = parse_expr(p);
        accept_tok(p, TOK_RPAREN);
        return e;
    }
    case TOK_LBRACK: {
        next_tok(p);
        s16 arr = alloc_ast(p, AST_ARRAY);
        s16 first = -1, last = -1;
        while (!p->err && peek_tok(p)->type != TOK_RBRACK && peek_tok(p)->type != TOK_EOF) {
            int sp = accept_tok(p, TOK_SPREAD);
            s16 item = alloc_ast(p, AST_ARG);
            s16 val = (peek_tok(p)->type == TOK_COMMA) ? alloc_ast(p, AST_LITERAL) : parse_assign(p);
            if (item >= 0) { p->vm->ast[item].a = val; p->vm->ast[item].op = (u8)sp; }
            if (first < 0) first = item;
            else if (last >= 0) p->vm->ast[last].b = item;
            last = item;
            if (!accept_tok(p, TOK_COMMA)) break;
        }
        accept_tok(p, TOK_RBRACK);
        if (arr >= 0) p->vm->ast[arr].a = first;
        return arr;
    }
    case TOK_LBRACE: {
        next_tok(p);
        s16 obj = alloc_ast(p, AST_OBJECT);
        s16 first = -1, last = -1;
        while (!p->err && peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
            s16 pr = alloc_ast(p, AST_PROP);
            if (pr < 0) break;
            if (accept_tok(p, TOK_SPREAD)) {
                /* ES2018 object spread `{ ...other }` */
                p->vm->ast[pr].op = 2;
                p->vm->ast[pr].b = parse_assign(p);
            } else if (accept_tok(p, TOK_LBRACK)) {
                p->vm->ast[pr].op = 1;
                p->vm->ast[pr].a = parse_assign(p);
                accept_tok(p, TOK_RBRACK);
                accept_tok(p, TOK_COLON);
                p->vm->ast[pr].b = parse_assign(p);
            } else {
                const struct js_tok *kt = next_tok(p);
                p->vm->ast[pr].str_ref = kt->str_ref;
                if (peek_tok(p)->type == TOK_LPAREN) {
                    /* Shorthand method `{ foo(x) { ... } }` */
                    p->vm->ast[pr].b = parse_func_common(p, kt->str_ref);
                } else if (accept_tok(p, TOK_COLON)) {
                    p->vm->ast[pr].b = parse_assign(p);
                } else {
                    /* Shorthand property `{ x }` */
                    s16 id = alloc_ast(p, AST_IDENT);
                    if (id >= 0) p->vm->ast[id].str_ref = kt->str_ref;
                    p->vm->ast[pr].b = id;
                }
            }
            if (first < 0) first = pr;
            else if (last >= 0) p->vm->ast[last].c = pr;
            last = pr;
            if (!accept_tok(p, TOK_COMMA)) break;
        }
        accept_tok(p, TOK_RBRACE);
        if (obj >= 0) p->vm->ast[obj].a = first;
        return obj;
    }
    default:
        next_tok(p);
        return alloc_ast(p, AST_NOP);
    }
}

static s16 parse_call_member(struct js_parser *p, int is_new_callee)
{
    s16 lhs = parse_primary(p);
    while (!p->err) {
        u8 tt = peek_tok(p)->type;
        if (tt == TOK_DOT || tt == TOK_QDOT) {
            int opt = (tt == TOK_QDOT);
            next_tok(p);
            if (opt && peek_tok(p)->type == TOK_LBRACK) {
                next_tok(p);
                s16 idx = parse_expr(p);
                accept_tok(p, TOK_RBRACK);
                s16 m = alloc_ast(p, AST_INDEX);
                if (m >= 0) { p->vm->ast[m].a = lhs; p->vm->ast[m].b = idx; p->vm->ast[m].op = 1; }
                lhs = m;
                continue;
            }
            if (opt && peek_tok(p)->type == TOK_LPAREN) {
                next_tok(p);
                s16 call = alloc_ast(p, AST_CALL);
                s16 first = -1, last = -1;
                while (!p->err && peek_tok(p)->type != TOK_RPAREN && peek_tok(p)->type != TOK_EOF) {
                    int sp = accept_tok(p, TOK_SPREAD);
                    s16 arg = alloc_ast(p, AST_ARG);
                    s16 v = parse_assign(p);
                    if (arg >= 0) { p->vm->ast[arg].a = v; p->vm->ast[arg].op = (u8)sp; }
                    if (first < 0) first = arg; else p->vm->ast[last].b = arg;
                    last = arg;
                    if (!accept_tok(p, TOK_COMMA)) break;
                }
                accept_tok(p, TOK_RPAREN);
                if (call >= 0) { p->vm->ast[call].a = lhs; p->vm->ast[call].b = first; p->vm->ast[call].op = 2; }
                lhs = call;
                continue;
            }
            const struct js_tok *prop = next_tok(p);
            s16 m = alloc_ast(p, AST_MEMBER);
            if (m >= 0) { p->vm->ast[m].a = lhs; p->vm->ast[m].str_ref = prop->str_ref; p->vm->ast[m].op = (u8)opt; }
            lhs = m;
        } else if (tt == TOK_LBRACK) {
            next_tok(p);
            s16 idx = parse_expr(p);
            accept_tok(p, TOK_RBRACK);
            s16 m = alloc_ast(p, AST_INDEX);
            if (m >= 0) { p->vm->ast[m].a = lhs; p->vm->ast[m].b = idx; }
            lhs = m;
        } else if (tt == TOK_LPAREN && !is_new_callee) {
            next_tok(p);
            s16 call = alloc_ast(p, AST_CALL);
            s16 first = -1, last = -1;
            while (!p->err && peek_tok(p)->type != TOK_RPAREN && peek_tok(p)->type != TOK_EOF) {
                int sp = accept_tok(p, TOK_SPREAD);
                s16 arg = alloc_ast(p, AST_ARG);
                s16 v = parse_assign(p);
                if (arg >= 0) { p->vm->ast[arg].a = v; p->vm->ast[arg].op = (u8)sp; }
                if (first < 0) first = arg; else p->vm->ast[last].b = arg;
                last = arg;
                if (!accept_tok(p, TOK_COMMA)) break;
            }
            accept_tok(p, TOK_RPAREN);
            if (call >= 0) { p->vm->ast[call].a = lhs; p->vm->ast[call].b = first; }
            lhs = call;
        } else {
            break;
        }
    }
    return lhs;
}

static s16 parse_unary(struct js_parser *p)
{
    u8 tt = peek_tok(p)->type;
    if (tt == TOK_AWAIT) { next_tok(p); return parse_unary(p); }
    if (tt == TOK_NEW) {
        next_tok(p);
        s16 callee = parse_call_member(p, 1);
        s16 first = -1, last = -1;
        if (accept_tok(p, TOK_LPAREN)) {
            while (!p->err && peek_tok(p)->type != TOK_RPAREN && peek_tok(p)->type != TOK_EOF) {
                int sp = accept_tok(p, TOK_SPREAD);
                s16 arg = alloc_ast(p, AST_ARG);
                s16 v = parse_assign(p);
                if (arg >= 0) { p->vm->ast[arg].a = v; p->vm->ast[arg].op = (u8)sp; }
                if (first < 0) first = arg; else p->vm->ast[last].b = arg;
                last = arg;
                if (!accept_tok(p, TOK_COMMA)) break;
            }
            accept_tok(p, TOK_RPAREN);
        }
        s16 call = alloc_ast(p, AST_CALL);
        if (call >= 0) { p->vm->ast[call].a = callee; p->vm->ast[call].b = first; p->vm->ast[call].op = 1; }
        return call;
    }
    if (tt == TOK_PLUS || tt == TOK_MINUS || tt == TOK_NOT || tt == TOK_BIT_NOT ||
        tt == TOK_TYPEOF || tt == TOK_VOID || tt == TOK_DELETE || tt == TOK_INC || tt == TOK_DEC) {
        next_tok(p);
        s16 opd = parse_unary(p);
        s16 u = alloc_ast(p, AST_UNARY);
        if (u >= 0) { p->vm->ast[u].op = tt; p->vm->ast[u].a = opd; p->vm->ast[u].b = 0; }
        return u;
    }
    s16 e = parse_call_member(p, 0);
    if (!peek_tok(p)->had_newline && (peek_tok(p)->type == TOK_INC || peek_tok(p)->type == TOK_DEC)) {
        u8 post = next_tok(p)->type;
        s16 u = alloc_ast(p, AST_UNARY);
        if (u >= 0) { p->vm->ast[u].op = post; p->vm->ast[u].a = e; p->vm->ast[u].b = 1; }
        return u;
    }
    return e;
}

static int bin_prec(u8 tok)
{
    switch (tok) {
    case TOK_POW:        return 11;
    case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: return 10;
    case TOK_PLUS: case TOK_MINUS: return 9;
    case TOK_SHL:  case TOK_SHR:   case TOK_USHR:    return 8;
    case TOK_LT:   case TOK_LTE:   case TOK_GT: case TOK_GTE:
    case TOK_IN:   case TOK_INSTANCEOF: return 7;
    case TOK_EQ:   case TOK_NEQ:   case TOK_SEQ: case TOK_SNEQ: return 6;
    case TOK_BIT_AND:    return 5;
    case TOK_BIT_XOR:    return 4;
    case TOK_BIT_OR:     return 3;
    case TOK_AND:        return 2;
    case TOK_OR: case TOK_NULLISH: return 1;
    default: return 0;
    }
}

static s16 parse_bin_rhs(struct js_parser *p, int min_prec)
{
    s16 lhs = parse_unary(p);
    while (!p->err) {
        u8 op = peek_tok(p)->type;
        int prec = bin_prec(op);
        if (prec < min_prec || prec == 0) break;
        next_tok(p);
        s16 rhs = parse_bin_rhs(p, op == TOK_POW ? prec : prec + 1);
        s16 b = alloc_ast(p, AST_BINARY);
        if (b >= 0) { p->vm->ast[b].op = op; p->vm->ast[b].a = lhs; p->vm->ast[b].b = rhs; }
        lhs = b;
    }
    return lhs;
}

static s16 parse_assign(struct js_parser *p)
{
    s16 lhs = parse_bin_rhs(p, 1);
    u8 op = peek_tok(p)->type;
    if (op == TOK_QUESTION) {
        next_tok(p);
        s16 t_ex = parse_assign(p);
        accept_tok(p, TOK_COLON);
        s16 f_ex = parse_assign(p);
        s16 tr = alloc_ast(p, AST_TERNARY);
        if (tr >= 0) { p->vm->ast[tr].a = lhs; p->vm->ast[tr].b = t_ex; p->vm->ast[tr].c = f_ex; }
        return tr;
    }
    if (op >= TOK_ASSIGN && op <= TOK_NULLISH_ASSIGN) {
        next_tok(p);
        s16 rhs = parse_assign(p);
        s16 as = alloc_ast(p, AST_ASSIGN_OP);
        if (as >= 0) { p->vm->ast[as].op = op; p->vm->ast[as].a = lhs; p->vm->ast[as].b = rhs; }
        return as;
    }
    return lhs;
}

static s16 parse_expr(struct js_parser *p)
{
    s16 e = parse_assign(p);
    while (accept_tok(p, TOK_COMMA)) {
        s16 rhs = parse_assign(p);
        s16 b = alloc_ast(p, AST_BINARY);
        if (b >= 0) { p->vm->ast[b].op = TOK_COMMA; p->vm->ast[b].a = e; p->vm->ast[b].b = rhs; }
        e = b;
    }
    return e;
}

static s16 parse_var_decl_list(struct js_parser *p, u8 decl_kind)
{
    s16 first = -1, last = -1;
    while (!p->err) {
        s16 vd = alloc_ast(p, AST_VAR_DECL);
        if (vd < 0) break;
        if (accept_tok(p, TOK_LBRACK)) {
            p->vm->ast[vd].op = (u8)(decl_kind | 4);
            p->vm->ast[vd].c = parse_array_pat(p);
            if (accept_tok(p, TOK_ASSIGN)) p->vm->ast[vd].a = parse_assign(p);
        } else if (accept_tok(p, TOK_LBRACE)) {
            p->vm->ast[vd].op = (u8)(decl_kind | 8);
            p->vm->ast[vd].c = parse_obj_pat(p);
            if (accept_tok(p, TOK_ASSIGN)) p->vm->ast[vd].a = parse_assign(p);
        } else {
            const struct js_tok *id = next_tok(p);
            p->vm->ast[vd].op = decl_kind; /* 0=var, 1=let, 2=const */
            p->vm->ast[vd].str_ref = id->str_ref;
            if (accept_tok(p, TOK_ASSIGN)) {
                p->vm->ast[vd].a = parse_assign(p);
            }
        }
        if (first < 0) first = vd;
        else p->vm->ast[last].b = vd;
        last = vd;
        if (!accept_tok(p, TOK_COMMA)) break;
    }
    return first;
}

static s16 parse_stmt(struct js_parser *p)
{
    const struct js_tok *t = peek_tok(p);
    if (t->type == TOK_ASYNC && p->pos + 1 < p->end && p->vm->tokens[p->pos + 1].type == TOK_FUNCTION) {
        next_tok(p);
        t = peek_tok(p);
    }

    switch (t->type) {
    case TOK_SEMI:
        next_tok(p);
        return alloc_ast(p, AST_NOP);
    case TOK_LBRACE: {
        next_tok(p);
        s16 blk = alloc_ast(p, AST_BLOCK);
        s16 first = -1, last = -1;
        u8 blk_flags = 0; /* bit 0: has let/const/func lexical decl, bit 1: has hoisted func decl */
        while (!p->err && peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
            s16 st = parse_stmt(p);
            if (st >= 0) {
                if (p->vm->ast[st].kind == AST_FUNC && p->vm->ast[st].str_ref) blk_flags |= 3;
                else if (p->vm->ast[st].kind == AST_VAR_DECL && (p->vm->ast[st].op & 3) != 0) blk_flags |= 1;
            }
            s16 link = alloc_ast(p, AST_ARG);
            if (link >= 0) p->vm->ast[link].a = st;
            if (first < 0) first = link; else p->vm->ast[last].b = link;
            last = link;
        }
        accept_tok(p, TOK_RBRACE);
        if (blk >= 0) { p->vm->ast[blk].a = first; p->vm->ast[blk].op = blk_flags; }
        return blk;
    }
    case TOK_VAR:
    case TOK_LET:
    case TOK_CONST: {
        u8 dk = (t->type == TOK_VAR) ? 0 : (t->type == TOK_LET ? 1 : 2);
        next_tok(p);
        s16 d = parse_var_decl_list(p, dk);
        consume_semi(p);
        return d;
    }
    case TOK_FUNCTION: {
        next_tok(p);
        u32 fname = 0;
        if (peek_tok(p)->type == TOK_IDENT) fname = next_tok(p)->str_ref;
        return parse_func_common(p, fname);
    }
    case TOK_IF: {
        next_tok(p);
        accept_tok(p, TOK_LPAREN);
        s16 cond = parse_expr(p);
        accept_tok(p, TOK_RPAREN);
        s16 th = parse_stmt(p);
        s16 el = accept_tok(p, TOK_ELSE) ? parse_stmt(p) : -1;
        s16 n = alloc_ast(p, AST_IF);
        if (n >= 0) { p->vm->ast[n].a = cond; p->vm->ast[n].b = th; p->vm->ast[n].c = el; }
        return n;
    }
    case TOK_WHILE: {
        next_tok(p);
        accept_tok(p, TOK_LPAREN);
        s16 cond = parse_expr(p);
        accept_tok(p, TOK_RPAREN);
        s16 body = parse_stmt(p);
        s16 n = alloc_ast(p, AST_WHILE);
        if (n >= 0) { p->vm->ast[n].a = cond; p->vm->ast[n].b = body; p->vm->ast[n].op = 0; }
        return n;
    }
    case TOK_DO: {
        next_tok(p);
        s16 body = parse_stmt(p);
        accept_tok(p, TOK_WHILE);
        accept_tok(p, TOK_LPAREN);
        s16 cond = parse_expr(p);
        accept_tok(p, TOK_RPAREN);
        consume_semi(p);
        s16 n = alloc_ast(p, AST_WHILE);
        if (n >= 0) { p->vm->ast[n].a = cond; p->vm->ast[n].b = body; p->vm->ast[n].op = 1; }
        return n;
    }
    case TOK_FOR: {
        next_tok(p);
        accept_tok(p, TOK_LPAREN);
        /* Detect `for (let x of arr)` / `for (const [k, v] of entries)` / `for (var k in obj)` */
        u32 saved = p->pos;
        if (peek_tok(p)->type == TOK_VAR || peek_tok(p)->type == TOK_LET || peek_tok(p)->type == TOK_CONST) next_tok(p);
        if (peek_tok(p)->type == TOK_IDENT || peek_tok(p)->type == TOK_LBRACK || peek_tok(p)->type == TOK_LBRACE) {
            u8 pat_flag = 0;
            u32 vname = 0;
            s16 pat_head = -1;
            if (accept_tok(p, TOK_LBRACK)) { pat_flag = 4; pat_head = parse_array_pat(p); }
            else if (accept_tok(p, TOK_LBRACE)) { pat_flag = 8; pat_head = parse_obj_pat(p); }
            else vname = next_tok(p)->str_ref;
            u8 nxt = peek_tok(p)->type;
            if (nxt == TOK_OF || nxt == TOK_IN) {
                next_tok(p);
                s16 iter_ex = parse_expr(p);
                accept_tok(p, TOK_RPAREN);
                s16 body = parse_stmt(p);
                s16 fi = alloc_ast(p, AST_FOR_ITER);
                if (fi >= 0) {
                    p->vm->ast[fi].op = (u8)(((nxt == TOK_IN) ? 1 : 0) | pat_flag);
                    p->vm->ast[fi].str_ref = vname;
                    p->vm->ast[fi].a = iter_ex;
                    p->vm->ast[fi].b = body;
                    p->vm->ast[fi].c = pat_head;
                }
                return fi;
            }
        }
        p->pos = saved;

        s16 init = -1;
        if (!accept_tok(p, TOK_SEMI)) {
            if (peek_tok(p)->type == TOK_VAR || peek_tok(p)->type == TOK_LET || peek_tok(p)->type == TOK_CONST) {
                u8 dk = (peek_tok(p)->type == TOK_VAR) ? 0 : 1;
                next_tok(p);
                init = parse_var_decl_list(p, dk);
            } else {
                init = parse_expr(p);
            }
            accept_tok(p, TOK_SEMI);
        }
        s16 cond = -1;
        if (!accept_tok(p, TOK_SEMI)) {
            cond = parse_expr(p);
            accept_tok(p, TOK_SEMI);
        }
        s16 step = -1;
        if (!accept_tok(p, TOK_RPAREN)) {
            step = parse_expr(p);
            accept_tok(p, TOK_RPAREN);
        }
        s16 body = parse_stmt(p);
        s16 pair = alloc_ast(p, AST_ARG);
        if (pair >= 0) { p->vm->ast[pair].a = cond; p->vm->ast[pair].b = step; }
        s16 fn = alloc_ast(p, AST_FOR);
        if (fn >= 0) { p->vm->ast[fn].a = init; p->vm->ast[fn].b = pair; p->vm->ast[fn].c = body; }
        return fn;
    }
    case TOK_SWITCH: {
        next_tok(p);
        accept_tok(p, TOK_LPAREN);
        s16 disc = parse_expr(p);
        accept_tok(p, TOK_RPAREN);
        accept_tok(p, TOK_LBRACE);
        s16 first_case = -1, last_case = -1;
        while (!p->err && peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
            s16 cs = alloc_ast(p, AST_CASE);
            if (cs < 0) break;
            if (accept_tok(p, TOK_CASE)) {
                p->vm->ast[cs].a = parse_expr(p);
                accept_tok(p, TOK_COLON);
            } else if (accept_tok(p, TOK_DEFAULT)) {
                p->vm->ast[cs].a = -1;
                accept_tok(p, TOK_COLON);
            } else {
                next_tok(p);
                continue;
            }
            s16 blk = alloc_ast(p, AST_BLOCK);
            s16 bf = -1, bl = -1;
            while (!p->err && peek_tok(p)->type != TOK_CASE && peek_tok(p)->type != TOK_DEFAULT &&
                   peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
                s16 st = parse_stmt(p);
                s16 lnk = alloc_ast(p, AST_ARG);
                if (lnk >= 0) p->vm->ast[lnk].a = st;
                if (bf < 0) bf = lnk; else p->vm->ast[bl].b = lnk;
                bl = lnk;
            }
            if (blk >= 0) p->vm->ast[blk].a = bf;
            p->vm->ast[cs].b = blk;
            if (first_case < 0) first_case = cs; else p->vm->ast[last_case].c = cs;
            last_case = cs;
        }
        accept_tok(p, TOK_RBRACE);
        s16 sw = alloc_ast(p, AST_SWITCH);
        if (sw >= 0) { p->vm->ast[sw].a = disc; p->vm->ast[sw].b = first_case; }
        return sw;
    }
    case TOK_RETURN: {
        next_tok(p);
        s16 r = alloc_ast(p, AST_RETURN);
        if (!peek_tok(p)->had_newline && peek_tok(p)->type != TOK_SEMI &&
            peek_tok(p)->type != TOK_RBRACE && peek_tok(p)->type != TOK_EOF) {
            if (r >= 0) p->vm->ast[r].a = parse_expr(p);
        }
        consume_semi(p);
        return r;
    }
    case TOK_BREAK:    next_tok(p); consume_semi(p); return alloc_ast(p, AST_BREAK);
    case TOK_CONTINUE: next_tok(p); consume_semi(p); return alloc_ast(p, AST_CONTINUE);
    case TOK_THROW: {
        next_tok(p);
        s16 th = alloc_ast(p, AST_THROW);
        if (th >= 0) p->vm->ast[th].a = parse_expr(p);
        consume_semi(p);
        return th;
    }
    case TOK_TRY: {
        next_tok(p);
        s16 tb = parse_stmt(p);
        s16 cb = -1, fb = -1;
        u32 cparam = 0;
        if (accept_tok(p, TOK_CATCH)) {
            if (accept_tok(p, TOK_LPAREN)) {
                if (peek_tok(p)->type == TOK_IDENT) cparam = next_tok(p)->str_ref;
                accept_tok(p, TOK_RPAREN);
            }
            cb = parse_stmt(p);
        }
        if (accept_tok(p, TOK_FINALLY)) fb = parse_stmt(p);
        s16 tr = alloc_ast(p, AST_TRY);
        if (tr >= 0) {
            p->vm->ast[tr].a = tb; p->vm->ast[tr].b = cb; p->vm->ast[tr].c = fb;
            p->vm->ast[tr].str_ref = cparam;
        }
        return tr;
    }
    default: {
        s16 ex = parse_expr(p);
        consume_semi(p);
        s16 st = alloc_ast(p, AST_EXPR_STMT);
        if (st >= 0) p->vm->ast[st].a = ex;
        return st;
    }
    }
}

static s16 js_parse_program(struct js_vm *vm, u32 tok_start, u32 tok_end)
{
    struct js_parser p;
    p.vm = vm;
    p.pos = tok_start;
    p.end = tok_end;
    p.err = 0;

    s16 prog = alloc_ast(&p, AST_PROGRAM);
    s16 first = -1, last = -1;
    while (!p.err && peek_tok(&p)->type != TOK_EOF) {
        s16 st = parse_stmt(&p);
        s16 lnk = alloc_ast(&p, AST_ARG);
        if (lnk >= 0) vm->ast[lnk].a = st;
        if (first < 0) first = lnk; else vm->ast[last].b = lnk;
        last = lnk;
    }
    if (prog >= 0) vm->ast[prog].a = first;
    return p.err ? -1 : prog;
}

/* ---- Type Coercion, JSON, Built-ins, DOM/Canvas2D & AST Evaluator ---- */

enum {
    FLOW_NONE = 0,
    FLOW_RETURN,
    FLOW_BREAK,
    FLOW_CONTINUE,
    FLOW_THROW
};

struct exec_ctx {
    s32 env;
    struct js_val this_val;
    u8  flow;
    struct js_val flow_val;
    int depth;
};

static int           check_budget(struct js_vm *vm);
static struct js_val eval_node(struct js_vm *vm, struct exec_ctx *ctx, s16 node_idx);
static void          exec_node(struct js_vm *vm, struct exec_ctx *ctx, s16 node_idx);
static struct js_val js_call_fn(struct js_vm *vm, struct js_val fn, struct js_val this_val,
                                int argc, const struct js_val *argv);

static int js_to_bool(const struct js_vm *vm, struct js_val v)
{
    switch (v.type) {
    case JV_UNDEF:
    case JV_NULL:
    case JV_NAN:   return 0;
    case JV_BOOL:  return v.u.num != 0;
    case JV_NUM:   return v.u.num != 0;
    case JV_STR:   return js_get_str(vm, v.u.str_ref)[0] != 0;
    default:       return 1;
    }
}

static s64 js_to_num(const struct js_vm *vm, struct js_val v, int *is_nan)
{
    if (is_nan) *is_nan = 0;
    switch (v.type) {
    case JV_UNDEF: if (is_nan) *is_nan = 1; return 0;
    case JV_NULL:  return 0;
    case JV_BOOL:  return v.u.num ? JS_SCALE : 0;
    case JV_NUM:   return v.u.num;
    case JV_NAN:   if (is_nan) *is_nan = 1; return 0;
    case JV_STR: {
        const char *s = js_get_str(vm, v.u.str_ref);
        int len = js_strlen(s);
        int i = 0;
        while (i < len && js_isspace((u8)s[i])) i++;
        if (i == len) return 0;
        int ok = 0;
        s64 n = js_parse_num_str(s, len, 0, &ok);
        if (!ok && is_nan) *is_nan = 1;
        return n;
    }
    default:
        if (is_nan) *is_nan = 1;
        return 0;
    }
}

static s32 js_to_int32(const struct js_vm *vm, struct js_val v)
{
    int nan = 0;
    s64 n = js_to_num(vm, v, &nan);
    if (nan) return 0;
    return (s32)s64_div(n, JS_SCALE);
}

static int js_val_to_cstr(struct js_vm *vm, struct js_val v, char *buf, int cap)
{
    if (cap <= 0) return 0;
    switch (v.type) {
    case JV_UNDEF: { const char *s = "undefined"; int l = 9; if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l; }
    case JV_NULL:  { const char *s = "null"; int l = 4; if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l; }
    case JV_BOOL:  { const char *s = v.u.num ? "true" : "false"; int l = js_strlen(s); if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l; }
    case JV_NAN:   { const char *s = "NaN"; int l = 3; if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l; }
    case JV_NUM:   return js_format_num(v.u.num, buf, cap);
    case JV_STR: {
        const char *s = js_get_str(vm, v.u.str_ref);
        int l = js_strlen(s);
        if (l >= cap) l = cap - 1;
        js_memcpy(buf, s, (u32)l);
        buf[l] = 0;
        return l;
    }
    case JV_OBJ: {
        if (v.u.idx >= 0 && v.u.idx < vm->obj_count && vm->objs[v.u.idx].kind == JOBJ_ARRAY) {
            int pos = 0;
            s32 len = vm->objs[v.u.idx].arr_len;
            for (s32 i = 0; i < len && pos + 2 < cap; i++) {
                if (i > 0) buf[pos++] = ',';
                struct js_val it = js_arr_get_idx(vm, v.u.idx, i);
                if (it.type != JV_UNDEF && it.type != JV_NULL)
                    pos += js_val_to_cstr(vm, it, buf + pos, cap - pos);
            }
            buf[pos] = 0;
            return pos;
        }
        const char *s = "[object Object]";
        int l = js_strlen(s);
        if (l >= cap) l = cap - 1;
        js_memcpy(buf, s, (u32)l); buf[l] = 0; return l;
    }
    case JV_DOM_NODE: {
        const char *s = (v.u.idx == -1) ? "[object HTMLDocument]" : (v.u.idx == -2 ? "[object Window]" : "[object HTMLElement]");
        int l = js_strlen(s); if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l;
    }
    default: {
        const char *s = "[function]";
        int l = js_strlen(s); if (l >= cap) l = cap - 1; js_memcpy(buf, s, (u32)l); buf[l] = 0; return l;
    }
    }
}

static struct js_val js_to_str_val(struct js_vm *vm, struct js_val v)
{
    if (v.type == JV_STR) return v;
    char tmp[512];
    int l = js_val_to_cstr(vm, v, tmp, sizeof(tmp));
    return js_mk_str(vm, tmp, l);
}

static int js_strict_eq(const struct js_vm *vm, struct js_val a, struct js_val b)
{
    if (a.type != b.type) return 0;
    if (a.type == JV_NAN) return 0;
    if (a.type == JV_UNDEF || a.type == JV_NULL) return 1;
    if (a.type == JV_BOOL || a.type == JV_NUM) return a.u.num == b.u.num;
    if (a.type == JV_STR) {
        if (a.u.str_ref == b.u.str_ref) return 1;
        return js_strcmp(js_get_str(vm, a.u.str_ref), js_get_str(vm, b.u.str_ref)) == 0;
    }
    return a.u.idx == b.u.idx && a.bound_id == b.bound_id && a.aux == b.aux;
}

static int js_loose_eq(const struct js_vm *vm, struct js_val a, struct js_val b)
{
    if (a.type == b.type) return js_strict_eq(vm, a, b);
    if ((a.type == JV_NULL && b.type == JV_UNDEF) || (a.type == JV_UNDEF && b.type == JV_NULL)) return 1;
    if (a.type == JV_NAN || b.type == JV_NAN) return 0;
    if ((a.type == JV_NUM || a.type == JV_BOOL) && (b.type == JV_STR || b.type == JV_BOOL || b.type == JV_NUM)) {
        int na = 0, nb = 0;
        s64 va = js_to_num(vm, a, &na), vb = js_to_num(vm, b, &nb);
        return !na && !nb && va == vb;
    }
    if (a.type == JV_STR && (b.type == JV_NUM || b.type == JV_BOOL)) {
        int na = 0, nb = 0;
        s64 va = js_to_num(vm, a, &na), vb = js_to_num(vm, b, &nb);
        return !na && !nb && va == vb;
    }
    return 0;
}

/* ---- Built-in Function IDs ---- */

enum {
    BI_NOP = 0,
    BI_CON_LOG, BI_CON_WARN, BI_CON_ERR, BI_CON_CLEAR,
    BI_ALERT, BI_CONFIRM,
    BI_PARSE_INT, BI_PARSE_FLOAT, BI_IS_NAN, BI_IS_FINITE, BI_IS_INTEGER,
    BI_NUM_CAST, BI_STR_CAST, BI_BOOL_CAST, BI_EVAL,
    BI_ENC_URI, BI_DEC_URI,
    BI_SET_TIMEOUT, BI_SET_INTERVAL, BI_CLEAR_TIMER, BI_RAF,
    BI_FETCH, BI_SCROLL_TO, BI_SCROLL_BY, BI_GET_COMP_STYLE,
    BI_DATE_NOW,
    /* Math */
    BI_MATH_ABS, BI_MATH_MIN, BI_MATH_MAX, BI_MATH_FLOOR, BI_MATH_CEIL, BI_MATH_ROUND,
    BI_MATH_SQRT, BI_MATH_POW, BI_MATH_SIN, BI_MATH_COS, BI_MATH_RAND, BI_MATH_SIGN, BI_MATH_HYPOT,
    /* JSON & Object & Array statics */
    BI_JSON_PARSE, BI_JSON_STRINGIFY,
    BI_OBJ_KEYS, BI_OBJ_VALUES, BI_OBJ_ENTRIES, BI_OBJ_FROM_ENTRIES, BI_OBJ_ASSIGN, BI_OBJ_HAS_OWN, BI_OBJ_HAS_OWN_PROP,
    BI_ARR_IS_ARRAY, BI_ARR_FROM, BI_STR_FROM_CHAR,
    /* Storage */
    BI_LS_GET, BI_LS_SET, BI_LS_REM, BI_LS_CLEAR,
    /* String methods (bound_id unused, this_val = JV_STR) */
    BI_STR_SLICE, BI_STR_SUBSTR, BI_STR_INDEXOF, BI_STR_LASTINDEXOF,
    BI_STR_INCLUDES, BI_STR_STARTS, BI_STR_ENDS, BI_STR_LOWER, BI_STR_UPPER,
    BI_STR_TRIM, BI_STR_TRIM_START, BI_STR_TRIM_END,
    BI_STR_PAD_START, BI_STR_PAD_END, BI_STR_AT,
    BI_STR_SPLIT, BI_STR_REPLACE, BI_STR_CHARAT, BI_STR_CHARCODE, BI_STR_REPEAT,
    /* Array methods (bound_id = obj_idx) */
    BI_ARR_PUSH, BI_ARR_POP, BI_ARR_SHIFT, BI_ARR_UNSHIFT,
    BI_ARR_SLICE, BI_ARR_SPLICE, BI_ARR_INDEXOF, BI_ARR_INCLUDES,
    BI_ARR_JOIN, BI_ARR_REVERSE, BI_ARR_CONCAT,
    BI_ARR_FOREACH, BI_ARR_MAP, BI_ARR_FILTER, BI_ARR_FIND, BI_ARR_FIND_INDEX,
    BI_ARR_SOME, BI_ARR_EVERY, BI_ARR_REDUCE, BI_ARR_FLAT, BI_ARR_AT, BI_ARR_FILL, BI_ARR_SORT,
    /* DOM document / element methods (bound_id = dom_node) */
    BI_DOC_BY_ID, BI_DOC_QS, BI_DOC_QSA, BI_DOC_BY_TAG, BI_DOC_BY_CLASS,
    BI_DOC_CREATE_EL, BI_DOC_CREATE_TXT,
    BI_EL_APPEND, BI_EL_PREPEND, BI_EL_INSERT_ADJ_HTML, BI_EL_INSERT_BEFORE, BI_EL_REMOVE_CHILD, BI_EL_REMOVE,
    BI_EL_REPLACE_WITH, BI_EL_TOGGLE_ATTR,
    BI_EL_GET_ATTR, BI_EL_SET_ATTR, BI_EL_REM_ATTR, BI_EL_HAS_ATTR,
    BI_EL_MATCHES, BI_EL_CLOSEST, BI_EL_RECT, BI_EL_CLICK, BI_EL_FOCUS,
    BI_EL_ADD_EV, BI_EL_REM_EV, BI_EL_GET_CTX,
    BI_CL_ADD, BI_CL_REM, BI_CL_TOGGLE, BI_CL_CONTAINS,
    BI_ST_SET_PROP, BI_ST_GET_PROP,
    BI_EV_PREVENT, BI_EV_STOP,
    BI_LOC_RELOAD, BI_LOC_ASSIGN,
    /* URLSearchParams methods (bound_id = obj_idx) */
    BI_USP_GET, BI_USP_SET, BI_USP_HAS, BI_USP_APPEND, BI_USP_DELETE, BI_USP_STR,
    /* Fetch Response / Promise helpers */
    BI_PROMISE_THEN, BI_PROMISE_CATCH, BI_RESP_TEXT, BI_RESP_JSON,
    /* XHR methods */
    BI_XHR_OPEN, BI_XHR_SEND, BI_XHR_HDR,
    /* Canvas 2D Context methods (bound_id = canvas_slot) */
    BI_C2D_FILL_RECT, BI_C2D_CLEAR_RECT, BI_C2D_STROKE_RECT,
    BI_C2D_FILL_TEXT, BI_C2D_MEAS_TEXT,
    BI_C2D_BEGIN, BI_C2D_CLOSE, BI_C2D_MOVETO, BI_C2D_LINETO, BI_C2D_RECT, BI_C2D_ARC,
    BI_C2D_FILL, BI_C2D_STROKE, BI_C2D_SAVE, BI_C2D_RESTORE, BI_C2D_TRANSLATE
};

static inline struct js_val jv_builtin(u8 id, s16 bound)
{
    struct js_val v = {JV_BUILTIN, id, bound, {0}};
    return v;
}

/* ---- Lightweight JSON Parser & Stringifier ---- */

struct json_p { struct js_vm *vm; const char *s; int pos, len; };

static void json_skip_ws(struct json_p *jp)
{
    while (jp->pos < jp->len && js_isspace((u8)jp->s[jp->pos])) jp->pos++;
}

static struct js_val json_parse_val(struct json_p *jp, int depth)
{
    if (depth > 24) return jv_null();
    json_skip_ws(jp);
    if (jp->pos >= jp->len) return jv_undef();
    char c = jp->s[jp->pos];
    if (c == 'n' && jp->pos + 4 <= jp->len && js_strncmp(jp->s + jp->pos, "null", 4) == 0) { jp->pos += 4; return jv_null(); }
    if (c == 't' && jp->pos + 4 <= jp->len && js_strncmp(jp->s + jp->pos, "true", 4) == 0) { jp->pos += 4; return jv_bool(1); }
    if (c == 'f' && jp->pos + 5 <= jp->len && js_strncmp(jp->s + jp->pos, "false", 5) == 0) { jp->pos += 5; return jv_bool(0); }
    if (c == '"') {
        jp->pos++;
        char buf[1024];
        int bl = 0;
        while (jp->pos < jp->len && jp->s[jp->pos] != '"') {
            char ch = jp->s[jp->pos++];
            if (ch == '\\' && jp->pos < jp->len) {
                char esc = jp->s[jp->pos++];
                if (esc == 'n') ch = '\n';
                else if (esc == 't') ch = '\t';
                else if (esc == 'r') ch = '\r';
                else ch = esc;
            }
            if (bl + 1 < (int)sizeof(buf)) buf[bl++] = ch;
        }
        if (jp->pos < jp->len && jp->s[jp->pos] == '"') jp->pos++;
        return js_mk_str(jp->vm, buf, bl);
    }
    if (c == '[') {
        jp->pos++;
        s32 arr = js_alloc_obj(jp->vm, JOBJ_ARRAY);
        if (arr < 0) return jv_null();
        s32 idx = 0;
        json_skip_ws(jp);
        if (jp->pos < jp->len && jp->s[jp->pos] == ']') { jp->pos++; struct js_val r = {JV_OBJ,0,0,{0}}; r.u.idx = arr; return r; }
        while (jp->pos < jp->len) {
            struct js_val it = json_parse_val(jp, depth + 1);
            js_arr_set_idx(jp->vm, arr, idx++, it);
            json_skip_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ',') { jp->pos++; continue; }
            if (jp->pos < jp->len && jp->s[jp->pos] == ']') { jp->pos++; break; }
            break;
        }
        struct js_val r = {JV_OBJ, 0, 0, {0}}; r.u.idx = arr; return r;
    }
    if (c == '{') {
        jp->pos++;
        s32 obj = js_alloc_obj(jp->vm, JOBJ_PLAIN);
        if (obj < 0) return jv_null();
        json_skip_ws(jp);
        if (jp->pos < jp->len && jp->s[jp->pos] == '}') { jp->pos++; struct js_val r = {JV_OBJ,0,0,{0}}; r.u.idx = obj; return r; }
        while (jp->pos < jp->len) {
            struct js_val kv = json_parse_val(jp, depth + 1);
            char key[128];
            js_val_to_cstr(jp->vm, kv, key, sizeof(key));
            json_skip_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ':') jp->pos++;
            struct js_val vv = json_parse_val(jp, depth + 1);
            js_obj_set_key(jp->vm, obj, key, vv);
            json_skip_ws(jp);
            if (jp->pos < jp->len && jp->s[jp->pos] == ',') { jp->pos++; continue; }
            if (jp->pos < jp->len && jp->s[jp->pos] == '}') { jp->pos++; break; }
            break;
        }
        struct js_val r = {JV_OBJ, 0, 0, {0}}; r.u.idx = obj; return r;
    }
    if (c == '-' || js_isdigit((u8)c)) {
        int s0 = jp->pos;
        if (jp->s[jp->pos] == '-') jp->pos++;
        while (jp->pos < jp->len && (js_isdigit((u8)jp->s[jp->pos]) || jp->s[jp->pos] == '.' ||
               jp->s[jp->pos] == 'e' || jp->s[jp->pos] == 'E' || jp->s[jp->pos] == '+' || jp->s[jp->pos] == '-')) {
            if ((jp->s[jp->pos] == '+' || jp->s[jp->pos] == '-') && jp->pos > s0 &&
                jp->s[jp->pos - 1] != 'e' && jp->s[jp->pos - 1] != 'E') break;
            jp->pos++;
        }
        int ok = 0;
        s64 n = js_parse_num_str(jp->s + s0, jp->pos - s0, 10, &ok);
        return ok ? jv_num(n) : jv_nan();
    }
    return jv_undef();
}

static int json_stringify_into(struct js_vm *vm, struct js_val v, char *out, int cap, int depth)
{
    if (cap < 4 || depth > 12) return 0;
    int pos = 0;
    if (v.type == JV_NULL || v.type == JV_UNDEF || v.type == JV_NAN) {
        js_memcpy(out, "null", 5); return 4;
    }
    if (v.type == JV_BOOL || v.type == JV_NUM) {
        return js_val_to_cstr(vm, v, out, cap);
    }
    if (v.type == JV_STR) {
        const char *s = js_get_str(vm, v.u.str_ref);
        out[pos++] = '"';
        for (int i = 0; s[i] && pos + 3 < cap; i++) {
            if (s[i] == '"' || s[i] == '\\') { out[pos++] = '\\'; out[pos++] = s[i]; }
            else if (s[i] == '\n') { out[pos++] = '\\'; out[pos++] = 'n'; }
            else out[pos++] = s[i];
        }
        out[pos++] = '"';
        out[pos] = 0;
        return pos;
    }
    if (v.type == JV_OBJ && v.u.idx >= 0 && v.u.idx < vm->obj_count) {
        const struct js_obj *o = &vm->objs[v.u.idx];
        if (o->kind == JOBJ_ARRAY) {
            out[pos++] = '[';
            for (s32 i = 0; i < o->arr_len && pos + 4 < cap; i++) {
                if (i > 0) out[pos++] = ',';
                pos += json_stringify_into(vm, js_arr_get_idx(vm, v.u.idx, i), out + pos, cap - pos, depth + 1);
            }
            if (pos + 1 < cap) out[pos++] = ']';
            out[pos] = 0;
            return pos;
        }
        out[pos++] = '{';
        int first = 1;
        for (s32 p = o->first_prop; p >= 0 && pos + 8 < cap; p = vm->props[p].next_prop) {
            if ((vm->props[p].key_ref & 0xC0000000u) == 0xC0000000u) continue;
            if (vm->props[p].val.type == JV_UNDEF || vm->props[p].val.type == JV_BUILTIN) continue;
            if (!first) out[pos++] = ',';
            first = 0;
            const char *k = js_get_str(vm, vm->props[p].key_ref);
            pos += json_stringify_into(vm, js_mk_cstr(vm, k), out + pos, cap - pos, depth + 1);
            if (pos + 2 < cap) out[pos++] = ':';
            pos += json_stringify_into(vm, vm->props[p].val, out + pos, cap - pos, depth + 1);
        }
        if (pos + 1 < cap) out[pos++] = '}';
        out[pos] = 0;
        return pos;
    }
    js_memcpy(out, "{}", 3);
    return 2;
}

/* ---- Inline CSS Style Property Updater (`el.style.backgroundColor = ...`) ---- */

static void camel_to_kebab(const char *in, char *out, int cap)
{
    if (js_strcmp(in, "cssFloat") == 0) { js_memcpy(out, "float", 6); return; }
    int o = 0;
    for (int i = 0; in[i] && o + 2 < cap; i++) {
        if (in[i] >= 'A' && in[i] <= 'Z') {
            out[o++] = '-';
            out[o++] = (char)(in[i] + 32);
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = 0;
}

static void dom_style_set_prop(struct dom_doc *doc, int node, const char *prop_kebab, const char *val)
{
    if (!doc || node <= 0 || (u32)node >= doc->node_count) return;
    const char *cur = dom_attr_get(doc, node, "style");
    char next_style[512];
    int o = 0;
    int plen = js_strlen(prop_kebab);
    if (cur && cur[0]) {
        int i = 0, clen = js_strlen(cur);
        while (i < clen) {
            while (i < clen && (js_isspace((u8)cur[i]) || cur[i] == ';')) i++;
            int ds = i;
            while (i < clen && cur[i] != ';') i++;
            int de = i;
            int colon = ds;
            while (colon < de && cur[colon] != ':') colon++;
            int ks = ds, ke = colon;
            while (ke > ks && js_isspace((u8)cur[ke - 1])) ke--;
            if (ke - ks == plen && js_strncasecmp(cur + ks, prop_kebab, plen) == 0) {
                continue; /* replaced below */
            }
            if (de > ds && o + (de - ds) + 3 < (int)sizeof(next_style)) {
                if (o > 0) { next_style[o++] = ';'; next_style[o++] = ' '; }
                js_memcpy(next_style + o, cur + ds, (u32)(de - ds));
                o += (de - ds);
            }
        }
    }
    if (val && val[0] && o + plen + js_strlen(val) + 5 < (int)sizeof(next_style)) {
        if (o > 0) { next_style[o++] = ';'; next_style[o++] = ' '; }
        js_memcpy(next_style + o, prop_kebab, (u32)plen);
        o += plen;
        next_style[o++] = ':';
        next_style[o++] = ' ';
        int vl = js_strlen(val);
        js_memcpy(next_style + o, val, (u32)vl);
        o += vl;
    }
    next_style[o] = 0;
    dom_attr_set(doc, node, "style", next_style);
}

static void dom_style_get_prop(const struct dom_doc *doc, int node, const char *prop_kebab, char *out, int cap)
{
    out[0] = 0;
    if (!doc || node <= 0 || (u32)node >= doc->node_count) return;
    const char *cur = dom_attr_get(doc, node, "style");
    if (!cur) return;
    int plen = js_strlen(prop_kebab), clen = js_strlen(cur), i = 0;
    while (i < clen) {
        while (i < clen && (js_isspace((u8)cur[i]) || cur[i] == ';')) i++;
        int ds = i;
        while (i < clen && cur[i] != ';') i++;
        int de = i, colon = ds;
        while (colon < de && cur[colon] != ':') colon++;
        if (colon >= de) continue;
        int ke = colon;
        while (ke > ds && js_isspace((u8)cur[ke - 1])) ke--;
        if (ke - ds == plen && js_strncasecmp(cur + ds, prop_kebab, plen) == 0) {
            int vs = colon + 1;
            while (vs < de && js_isspace((u8)cur[vs])) vs++;
            while (de > vs && js_isspace((u8)cur[de - 1])) de--;
            int vl = de - vs;
            if (vl >= cap) vl = cap - 1;
            js_memcpy(out, cur + vs, (u32)vl);
            out[vl] = 0;
            return;
        }
    }
}

/* ---- Register Event Listener ---- */

static void js_add_listener(struct js_vm *vm, int target_node, const char *type, struct js_val fn, int replace_inline)
{
    if (!type || !type[0]) return;
    if (fn.type != JV_OBJ && fn.type != JV_BUILTIN) return;
    if (replace_inline) {
        for (int i = 0; i < vm->listener_hwm; i++) {
            if (vm->listeners[i].used == 2 && vm->listeners[i].target_node == target_node &&
                js_strncasecmp(vm->listeners[i].type, type, 23) == 0) {
                vm->listeners[i].fn = fn;
                goto mark_click;
            }
        }
    }
    for (int i = 0; i < JS_MAX_LISTENERS; i++) {
        if (i >= vm->listener_hwm || !vm->listeners[i].used) {
            if (i >= vm->listener_hwm) vm->listener_hwm = i + 1;
            vm->listeners[i].used = replace_inline ? 2 : 1;
            vm->listeners[i].target_node = (s16)target_node;
            int tl = js_strlen(type);
            if (tl > 23) tl = 23;
            for (int k = 0; k < tl; k++) vm->listeners[i].type[k] = (char)js_tolower((u8)type[k]);
            vm->listeners[i].type[tl] = 0;
            vm->listeners[i].fn = fn;
            break;
        }
    }
mark_click:
    if (target_node > 0 && vm->doc && (u32)target_node < vm->doc->node_count &&
        (js_strncasecmp(type, "click", 5) == 0 || js_strncasecmp(type, "mousedown", 9) == 0)) {
        vm->doc->nodes[target_node].flags |= DOM_F_HAS_CLICK;
        vm->doc->dirty_gen++;
    }
}

/* ---- Property Read & Write across Objects, Arrays, Strings, DOM, Style, Canvas2D ---- */

static struct js_val js_prop_get(struct js_vm *vm, struct js_val obj, const char *prop)
{
    if (!prop) return jv_undef();

    /* String properties & methods (first-char dispatched) */
    if (obj.type == JV_STR) {
        const char *s = js_get_str(vm, obj.u.str_ref);
        if (js_isdigit((u8)prop[0])) {
            int ok = 0;
            s32 idx = (s32)s64_div(js_parse_num_str(prop, js_strlen(prop), 10, &ok), JS_SCALE);
            int sl = js_strlen(s);
            if (ok && idx >= 0 && idx < sl) return js_mk_str(vm, s + idx, 1);
            return jv_undef();
        }
        switch (prop[0]) {
        case 'a': if (js_strcmp(prop, "at") == 0)          return jv_builtin(BI_STR_AT, 0); break;
        case 'c':
            if (js_strcmp(prop, "charAt") == 0)            return jv_builtin(BI_STR_CHARAT, 0);
            if (js_strcmp(prop, "charCodeAt") == 0)        return jv_builtin(BI_STR_CHARCODE, 0);
            break;
        case 'e': if (js_strcmp(prop, "endsWith") == 0)    return jv_builtin(BI_STR_ENDS, 0); break;
        case 'i':
            if (js_strcmp(prop, "includes") == 0)          return jv_builtin(BI_STR_INCLUDES, 0);
            if (js_strcmp(prop, "indexOf") == 0)           return jv_builtin(BI_STR_INDEXOF, 0);
            break;
        case 'l':
            if (js_strcmp(prop, "length") == 0)            return jv_int(js_strlen(s));
            if (js_strcmp(prop, "lastIndexOf") == 0)       return jv_builtin(BI_STR_LASTINDEXOF, 0);
            break;
        case 'p':
            if (js_strcmp(prop, "padStart") == 0)          return jv_builtin(BI_STR_PAD_START, 0);
            if (js_strcmp(prop, "padEnd") == 0)            return jv_builtin(BI_STR_PAD_END, 0);
            break;
        case 'r':
            if (js_strcmp(prop, "replace") == 0 || js_strcmp(prop, "replaceAll") == 0) return jv_builtin(BI_STR_REPLACE, 0);
            if (js_strcmp(prop, "repeat") == 0)            return jv_builtin(BI_STR_REPEAT, 0);
            break;
        case 's':
            if (js_strcmp(prop, "slice") == 0)             return jv_builtin(BI_STR_SLICE, 0);
            if (js_strcmp(prop, "split") == 0)             return jv_builtin(BI_STR_SPLIT, 0);
            if (js_strcmp(prop, "startsWith") == 0)        return jv_builtin(BI_STR_STARTS, 0);
            if (js_strcmp(prop, "substring") == 0 || js_strcmp(prop, "substr") == 0) return jv_builtin(BI_STR_SUBSTR, 0);
            break;
        case 't':
            if (js_strcmp(prop, "trim") == 0)              return jv_builtin(BI_STR_TRIM, 0);
            if (js_strcmp(prop, "trimStart") == 0)         return jv_builtin(BI_STR_TRIM_START, 0);
            if (js_strcmp(prop, "trimEnd") == 0)           return jv_builtin(BI_STR_TRIM_END, 0);
            if (js_strcmp(prop, "toLowerCase") == 0)       return jv_builtin(BI_STR_LOWER, 0);
            if (js_strcmp(prop, "toUpperCase") == 0)       return jv_builtin(BI_STR_UPPER, 0);
            if (js_strcmp(prop, "toString") == 0)          return jv_builtin(BI_STR_CAST, 0);
            break;
        }
        return jv_undef();
    }

    if (obj.type == JV_NUM || obj.type == JV_BOOL) {
        if (js_strcmp(prop, "toString") == 0 || js_strcmp(prop, "toFixed") == 0)
            return jv_builtin(BI_STR_CAST, 0);
        return jv_undef();
    }

    if (obj.type == JV_BUILTIN) {
        if (obj.aux == BI_STR_CAST && js_strcmp(prop, "fromCharCode") == 0) return jv_builtin(BI_STR_FROM_CHAR, 0);
        if (obj.aux == BI_NUM_CAST) {
            if (js_strcmp(prop, "isNaN") == 0)      return jv_builtin(BI_IS_NAN, 0);
            if (js_strcmp(prop, "isFinite") == 0)   return jv_builtin(BI_IS_FINITE, 0);
            if (js_strcmp(prop, "isInteger") == 0)  return jv_builtin(BI_IS_INTEGER, 0);
            if (js_strcmp(prop, "parseInt") == 0)   return jv_builtin(BI_PARSE_INT, 0);
            if (js_strcmp(prop, "parseFloat") == 0) return jv_builtin(BI_PARSE_FLOAT, 0);
        }
        return jv_undef();
    }

    /* JS Object / Array / Function */
    if (obj.type == JV_OBJ && obj.u.idx >= 0 && obj.u.idx < vm->obj_count) {
        s32 oidx = obj.u.idx;
        const struct js_obj *o = &vm->objs[oidx];
        if (o->kind == JOBJ_ARRAY) {
            if (js_isdigit((u8)prop[0])) {
                int ok = 0;
                s32 ai = (s32)s64_div(js_parse_num_str(prop, js_strlen(prop), 10, &ok), JS_SCALE);
                if (ok) return js_arr_get_idx(vm, oidx, ai);
            }
            switch (prop[0]) {
            case 'a': if (js_strcmp(prop, "at") == 0)        return jv_builtin(BI_ARR_AT, (s16)oidx); break;
            case 'c': if (js_strcmp(prop, "concat") == 0)    return jv_builtin(BI_ARR_CONCAT, (s16)oidx); break;
            case 'e': if (js_strcmp(prop, "every") == 0)     return jv_builtin(BI_ARR_EVERY, (s16)oidx); break;
            case 'f':
                if (js_strcmp(prop, "forEach") == 0)         return jv_builtin(BI_ARR_FOREACH, (s16)oidx);
                if (js_strcmp(prop, "filter") == 0)          return jv_builtin(BI_ARR_FILTER, (s16)oidx);
                if (js_strcmp(prop, "find") == 0)            return jv_builtin(BI_ARR_FIND, (s16)oidx);
                if (js_strcmp(prop, "findIndex") == 0)       return jv_builtin(BI_ARR_FIND_INDEX, (s16)oidx);
                if (js_strcmp(prop, "flat") == 0)            return jv_builtin(BI_ARR_FLAT, (s16)oidx);
                if (js_strcmp(prop, "fill") == 0)            return jv_builtin(BI_ARR_FILL, (s16)oidx);
                break;
            case 'i':
                if (js_strcmp(prop, "indexOf") == 0)         return jv_builtin(BI_ARR_INDEXOF, (s16)oidx);
                if (js_strcmp(prop, "includes") == 0)        return jv_builtin(BI_ARR_INCLUDES, (s16)oidx);
                break;
            case 'j': if (js_strcmp(prop, "join") == 0)      return jv_builtin(BI_ARR_JOIN, (s16)oidx); break;
            case 'l': if (js_strcmp(prop, "length") == 0)    return jv_int(o->arr_len); break;
            case 'm': if (js_strcmp(prop, "map") == 0)       return jv_builtin(BI_ARR_MAP, (s16)oidx); break;
            case 'p':
                if (js_strcmp(prop, "push") == 0)            return jv_builtin(BI_ARR_PUSH, (s16)oidx);
                if (js_strcmp(prop, "pop") == 0)             return jv_builtin(BI_ARR_POP, (s16)oidx);
                break;
            case 'r':
                if (js_strcmp(prop, "reduce") == 0)          return jv_builtin(BI_ARR_REDUCE, (s16)oidx);
                if (js_strcmp(prop, "reverse") == 0)         return jv_builtin(BI_ARR_REVERSE, (s16)oidx);
                break;
            case 's':
                if (js_strcmp(prop, "slice") == 0)           return jv_builtin(BI_ARR_SLICE, (s16)oidx);
                if (js_strcmp(prop, "splice") == 0)          return jv_builtin(BI_ARR_SPLICE, (s16)oidx);
                if (js_strcmp(prop, "shift") == 0)           return jv_builtin(BI_ARR_SHIFT, (s16)oidx);
                if (js_strcmp(prop, "some") == 0)            return jv_builtin(BI_ARR_SOME, (s16)oidx);
                if (js_strcmp(prop, "sort") == 0)            return jv_builtin(BI_ARR_SORT, (s16)oidx);
                break;
            case 'u': if (js_strcmp(prop, "unshift") == 0)   return jv_builtin(BI_ARR_UNSHIFT, (s16)oidx); break;
            }
        }
        int found = 0;
        struct js_val ov = js_obj_get_key(vm, oidx, prop, &found);
        if (found) return ov;
        if (prop[0] == 'h' && js_strcmp(prop, "hasOwnProperty") == 0)
            return jv_builtin(BI_OBJ_HAS_OWN_PROP, (s16)oidx);
        return jv_undef();
    }

    /* el.style proxy */
    if (obj.type == JV_DOM_STYLE) {
        if (js_strcmp(prop, "setProperty") == 0) return jv_builtin(BI_ST_SET_PROP, obj.bound_id);
        if (js_strcmp(prop, "getPropertyValue") == 0) return jv_builtin(BI_ST_GET_PROP, obj.bound_id);
        if (js_strcmp(prop, "cssText") == 0) {
            const char *st = dom_attr_get(vm->doc, obj.bound_id, "style");
            return js_mk_cstr(vm, st ? st : "");
        }
        char kebab[64], val[128];
        camel_to_kebab(prop, kebab, sizeof(kebab));
        dom_style_get_prop(vm->doc, obj.bound_id, kebab, val, sizeof(val));
        return js_mk_cstr(vm, val);
    }

    /* el.classList proxy */
    if (obj.type == JV_DOM_CLASS) {
        if (js_strcmp(prop, "add") == 0)      return jv_builtin(BI_CL_ADD, obj.bound_id);
        if (js_strcmp(prop, "remove") == 0)   return jv_builtin(BI_CL_REM, obj.bound_id);
        if (js_strcmp(prop, "toggle") == 0)   return jv_builtin(BI_CL_TOGGLE, obj.bound_id);
        if (js_strcmp(prop, "contains") == 0) return jv_builtin(BI_CL_CONTAINS, obj.bound_id);
        if (js_strcmp(prop, "value") == 0) {
            const char *cl = dom_attr_get(vm->doc, obj.bound_id, "class");
            return js_mk_cstr(vm, cl ? cl : "");
        }
        return jv_undef();
    }

    /* el.dataset proxy */
    if (obj.type == JV_DOM_DATASET) {
        char attr_name[80];
        js_memcpy(attr_name, "data-", 5);
        camel_to_kebab(prop, attr_name + 5, sizeof(attr_name) - 5);
        const char *av = dom_attr_get(vm->doc, obj.bound_id, attr_name);
        return av ? js_mk_cstr(vm, av) : jv_undef();
    }

    /* Canvas 2D Context */
    if (obj.type == JV_CANVAS_CTX) {
        int slot = obj.bound_id;
        if (slot < 0 || slot >= CSS_MAX_CANVASES) return jv_undef();
        if (js_strcmp(prop, "fillRect") == 0)      return jv_builtin(BI_C2D_FILL_RECT, (s16)slot);
        if (js_strcmp(prop, "clearRect") == 0)     return jv_builtin(BI_C2D_CLEAR_RECT, (s16)slot);
        if (js_strcmp(prop, "strokeRect") == 0)    return jv_builtin(BI_C2D_STROKE_RECT, (s16)slot);
        if (js_strcmp(prop, "fillText") == 0 || js_strcmp(prop, "strokeText") == 0)
            return jv_builtin(BI_C2D_FILL_TEXT, (s16)slot);
        if (js_strcmp(prop, "measureText") == 0)   return jv_builtin(BI_C2D_MEAS_TEXT, (s16)slot);
        if (js_strcmp(prop, "beginPath") == 0)     return jv_builtin(BI_C2D_BEGIN, (s16)slot);
        if (js_strcmp(prop, "closePath") == 0)     return jv_builtin(BI_C2D_CLOSE, (s16)slot);
        if (js_strcmp(prop, "moveTo") == 0)        return jv_builtin(BI_C2D_MOVETO, (s16)slot);
        if (js_strcmp(prop, "lineTo") == 0)        return jv_builtin(BI_C2D_LINETO, (s16)slot);
        if (js_strcmp(prop, "rect") == 0)          return jv_builtin(BI_C2D_RECT, (s16)slot);
        if (js_strcmp(prop, "arc") == 0)           return jv_builtin(BI_C2D_ARC, (s16)slot);
        if (js_strcmp(prop, "fill") == 0)          return jv_builtin(BI_C2D_FILL, (s16)slot);
        if (js_strcmp(prop, "stroke") == 0)        return jv_builtin(BI_C2D_STROKE, (s16)slot);
        if (js_strcmp(prop, "save") == 0)          return jv_builtin(BI_C2D_SAVE, (s16)slot);
        if (js_strcmp(prop, "restore") == 0)       return jv_builtin(BI_C2D_RESTORE, (s16)slot);
        if (js_strcmp(prop, "translate") == 0)     return jv_builtin(BI_C2D_TRANSLATE, (s16)slot);
        if (js_strcmp(prop, "lineWidth") == 0)     return jv_int(vm->ctx2d[slot].line_width);
        return jv_builtin(BI_NOP, 0); /* graceful stub for setLineDash, shadowBlur, etc. */
    }

    /* Window (-2), Document (-1), or DOM Element (>0) */
    if (obj.type == JV_DOM_NODE && vm->doc) {
        int dn = obj.u.idx;
        if (js_strcmp(prop, "addEventListener") == 0)    return jv_builtin(BI_EL_ADD_EV, (s16)dn);
        if (js_strcmp(prop, "removeEventListener") == 0) return jv_builtin(BI_EL_REM_EV, (s16)dn);

        if (dn == -2) { /* window */
            if (js_strcmp(prop, "innerWidth") == 0)  return jv_int(vm->vp_w);
            if (js_strcmp(prop, "innerHeight") == 0) return jv_int(vm->vp_h);
            if (js_strcmp(prop, "scrollX") == 0 || js_strcmp(prop, "pageXOffset") == 0) return jv_int(vm->scroll_x);
            if (js_strcmp(prop, "scrollY") == 0 || js_strcmp(prop, "pageYOffset") == 0) return jv_int(vm->scroll_y);
            if (js_strcmp(prop, "document") == 0) return jv_dom(-1);
            if (js_strcmp(prop, "window") == 0 || js_strcmp(prop, "self") == 0 || js_strcmp(prop, "globalThis") == 0) return jv_dom(-2);
            struct js_val gv;
            if (js_env_get(vm, vm->global_env, prop, &gv)) return gv;
            return jv_undef();
        }

        if (dn == -1) { /* document */
            if (js_strcmp(prop, "getElementById") == 0)       return jv_builtin(BI_DOC_BY_ID, -1);
            if (js_strcmp(prop, "querySelector") == 0)        return jv_builtin(BI_DOC_QS, 0);
            if (js_strcmp(prop, "querySelectorAll") == 0)     return jv_builtin(BI_DOC_QSA, 0);
            if (js_strcmp(prop, "getElementsByTagName") == 0) return jv_builtin(BI_DOC_BY_TAG, 0);
            if (js_strcmp(prop, "getElementsByClassName") == 0) return jv_builtin(BI_DOC_BY_CLASS, 0);
            if (js_strcmp(prop, "createElement") == 0)        return jv_builtin(BI_DOC_CREATE_EL, -1);
            if (js_strcmp(prop, "createTextNode") == 0)       return jv_builtin(BI_DOC_CREATE_TXT, -1);
            if (js_strcmp(prop, "createDocumentFragment") == 0) return jv_builtin(BI_DOC_CREATE_EL, -2);
            if (js_strcmp(prop, "body") == 0)            return vm->doc->body_node > 0 ? jv_dom(vm->doc->body_node) : jv_null();
            if (js_strcmp(prop, "head") == 0)            return vm->doc->head_node > 0 ? jv_dom(vm->doc->head_node) : jv_null();
            if (js_strcmp(prop, "documentElement") == 0) return vm->doc->html_node > 0 ? jv_dom(vm->doc->html_node) : jv_null();
            if (js_strcmp(prop, "title") == 0)           return js_mk_cstr(vm, vm->doc->title);
            if (js_strcmp(prop, "readyState") == 0)      return js_mk_cstr(vm, "complete");
            if (js_strcmp(prop, "URL") == 0 || js_strcmp(prop, " documentURI") == 0) return js_mk_cstr(vm, vm->doc->base_url);
            if (js_strcmp(prop, "cookie") == 0) {
                char cbuf[4096];                 /* (cookies up to WF_COOKIE_VALUE_MAX, whole ones only) */
                web_cookie_header(vm->doc->base_url, cbuf, sizeof(cbuf));
                return js_mk_cstr(vm, cbuf);
            }
            return jv_undef();
        }

        if (dn <= 0 || (u32)dn >= vm->doc->node_count) return jv_undef();
        const struct dom_node *n = &vm->doc->nodes[dn];

        if (js_strcmp(prop, "nodeType") == 0) return jv_int(n->type == DOM_ELEMENT ? 1 : 3);
        if (js_strcmp(prop, "tagName") == 0 || js_strcmp(prop, "nodeName") == 0) {
            const char *tn = dom_tag_name(vm->doc, dn);
            char up[32]; int k = 0;
            while (tn[k] && k < 31) { up[k] = (char)js_toupper((u8)tn[k]); k++; }
            up[k] = 0;
            return js_mk_str(vm, up, k);
        }
        if (js_strcmp(prop, "id") == 0) return js_mk_cstr(vm, n->id_off ? dom_str(vm->doc, n->id_off) : "");
        if (js_strcmp(prop, "className") == 0) return js_mk_cstr(vm, n->class_off ? dom_str(vm->doc, n->class_off) : "");
        if (js_strcmp(prop, "textContent") == 0 || js_strcmp(prop, "innerText") == 0) {
            char tb[1024];
            int l = dom_get_text_content(vm->doc, dn, tb, sizeof(tb));
            return js_mk_str(vm, tb, l);
        }
        if (js_strcmp(prop, "innerHTML") == 0) {
            char tb[1024];
            int l = dom_get_text_content(vm->doc, dn, tb, sizeof(tb));
            return js_mk_str(vm, tb, l);
        }
        if (js_strcmp(prop, "value") == 0) {
            if (n->tag == TAG_SELECT) {
                int idx_o = 0;
                for (int ch = n->first_child; ch >= 0; ch = vm->doc->nodes[ch].next_sib) {
                    if (vm->doc->nodes[ch].type == DOM_ELEMENT && vm->doc->nodes[ch].tag == TAG_OPTION) {
                        if (idx_o == n->selected_idx) {
                            const char *va = dom_attr_get(vm->doc, ch, "value");
                            if (va) return js_mk_cstr(vm, va);
                            char ob[128]; dom_get_text_content(vm->doc, ch, ob, sizeof(ob));
                            return js_mk_cstr(vm, ob);
                        }
                        idx_o++;
                    }
                }
            }
            return js_mk_cstr(vm, dom_input_value(vm->doc, dn));
        }
        if (js_strcmp(prop, "checked") == 0)  return jv_bool((n->flags & DOM_F_CHECKED) != 0);
        if (js_strcmp(prop, "disabled") == 0) return jv_bool((n->flags & DOM_F_DISABLED) != 0);
        if (js_strcmp(prop, "hidden") == 0)   return jv_bool((n->flags & DOM_F_HIDDEN) != 0);
        if (js_strcmp(prop, "open") == 0)     return jv_bool((n->flags & DOM_F_OPEN) != 0);
        if (js_strcmp(prop, "selectedIndex") == 0) return jv_int(n->selected_idx >= 0 ? n->selected_idx : 0);
        if (js_strcmp(prop, "offsetWidth") == 0 || js_strcmp(prop, "clientWidth") == 0)   return jv_int(n->box_w);
        if (js_strcmp(prop, "offsetHeight") == 0 || js_strcmp(prop, "clientHeight") == 0) return jv_int(n->box_h);
        if (js_strcmp(prop, "offsetLeft") == 0) return jv_int(n->box_x);
        if (js_strcmp(prop, "offsetTop") == 0)  return jv_int(n->box_y);
        if (js_strcmp(prop, "width") == 0 && n->tag == TAG_CANVAS) {
            const struct web_canvas_slot *cv = css_canvas_get(vm->ls, n->canvas_slot);
            return jv_int(cv ? cv->w : 300);
        }
        if (js_strcmp(prop, "height") == 0 && n->tag == TAG_CANVAS) {
            const struct web_canvas_slot *cv = css_canvas_get(vm->ls, n->canvas_slot);
            return jv_int(cv ? cv->h : 150);
        }
        if (js_strcmp(prop, "style") == 0)     { struct js_val sv = {JV_DOM_STYLE, 0, (s16)dn, {0}}; return sv; }
        if (js_strcmp(prop, "classList") == 0) { struct js_val cv = {JV_DOM_CLASS, 0, (s16)dn, {0}}; return cv; }
        if (js_strcmp(prop, "dataset") == 0)   { struct js_val dv = {JV_DOM_DATASET, 0, (s16)dn, {0}}; return dv; }

        if (js_strcmp(prop, "parentElement") == 0 || js_strcmp(prop, "parentNode") == 0)
            return n->parent > 0 ? jv_dom(n->parent) : jv_null();
        if (js_strcmp(prop, "firstChild") == 0) return n->first_child > 0 ? jv_dom(n->first_child) : jv_null();
        if (js_strcmp(prop, "lastChild") == 0)  return n->last_child > 0 ? jv_dom(n->last_child) : jv_null();
        if (js_strcmp(prop, "firstElementChild") == 0) {
            for (int c = n->first_child; c > 0; c = vm->doc->nodes[c].next_sib)
                if (vm->doc->nodes[c].type == DOM_ELEMENT) return jv_dom(c);
            return jv_null();
        }
        if (js_strcmp(prop, "lastElementChild") == 0) {
            for (int c = n->last_child; c > 0; c = vm->doc->nodes[c].prev_sib)
                if (vm->doc->nodes[c].type == DOM_ELEMENT) return jv_dom(c);
            return jv_null();
        }
        if (js_strcmp(prop, "nextElementSibling") == 0) {
            for (int c = n->next_sib; c > 0; c = vm->doc->nodes[c].next_sib)
                if (vm->doc->nodes[c].type == DOM_ELEMENT) return jv_dom(c);
            return jv_null();
        }
        if (js_strcmp(prop, "previousElementSibling") == 0) {
            for (int c = n->prev_sib; c > 0; c = vm->doc->nodes[c].prev_sib)
                if (vm->doc->nodes[c].type == DOM_ELEMENT) return jv_dom(c);
            return jv_null();
        }
        if (js_strcmp(prop, "children") == 0 || js_strcmp(prop, "childNodes") == 0) {
            int elem_only = (prop[5] == 'r'); /* children vs childNodes */
            s32 arr = js_alloc_obj(vm, JOBJ_ARRAY);
            if (arr < 0) return jv_null();
            s32 ai = 0;
            for (int c = n->first_child; c > 0; c = vm->doc->nodes[c].next_sib) {
                if (!elem_only || vm->doc->nodes[c].type == DOM_ELEMENT)
                    js_arr_set_idx(vm, arr, ai++, jv_dom(c));
            }
            struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = arr; return rv;
        }

        if (js_strcmp(prop, "querySelector") == 0)        return jv_builtin(BI_DOC_QS, (s16)dn);
        if (js_strcmp(prop, "querySelectorAll") == 0)     return jv_builtin(BI_DOC_QSA, (s16)dn);
        if (js_strcmp(prop, "getElementsByTagName") == 0) return jv_builtin(BI_DOC_BY_TAG, (s16)dn);
        if (js_strcmp(prop, "getElementsByClassName") == 0) return jv_builtin(BI_DOC_BY_CLASS, (s16)dn);
        if (js_strcmp(prop, "appendChild") == 0 || js_strcmp(prop, "append") == 0) return jv_builtin(BI_EL_APPEND, (s16)dn);
        if (js_strcmp(prop, "prepend") == 0)              return jv_builtin(BI_EL_PREPEND, (s16)dn);
        if (js_strcmp(prop, "insertAdjacentHTML") == 0)   return jv_builtin(BI_EL_INSERT_ADJ_HTML, (s16)dn);
        if (js_strcmp(prop, "insertBefore") == 0)         return jv_builtin(BI_EL_INSERT_BEFORE, (s16)dn);
        if (js_strcmp(prop, "removeChild") == 0)          return jv_builtin(BI_EL_REMOVE_CHILD, (s16)dn);
        if (js_strcmp(prop, "remove") == 0)               return jv_builtin(BI_EL_REMOVE, (s16)dn);
        if (js_strcmp(prop, "replaceWith") == 0)          return jv_builtin(BI_EL_REPLACE_WITH, (s16)dn);
        if (js_strcmp(prop, "getAttribute") == 0)         return jv_builtin(BI_EL_GET_ATTR, (s16)dn);
        if (js_strcmp(prop, "setAttribute") == 0)         return jv_builtin(BI_EL_SET_ATTR, (s16)dn);
        if (js_strcmp(prop, "removeAttribute") == 0)      return jv_builtin(BI_EL_REM_ATTR, (s16)dn);
        if (js_strcmp(prop, "hasAttribute") == 0)         return jv_builtin(BI_EL_HAS_ATTR, (s16)dn);
        if (js_strcmp(prop, "toggleAttribute") == 0)      return jv_builtin(BI_EL_TOGGLE_ATTR, (s16)dn);
        if (js_strcmp(prop, "matches") == 0)              return jv_builtin(BI_EL_MATCHES, (s16)dn);
        if (js_strcmp(prop, "closest") == 0)              return jv_builtin(BI_EL_CLOSEST, (s16)dn);
        if (js_strcmp(prop, "getBoundingClientRect") == 0) return jv_builtin(BI_EL_RECT, (s16)dn);
        if (js_strcmp(prop, "click") == 0)                return jv_builtin(BI_EL_CLICK, (s16)dn);
        if (js_strcmp(prop, "focus") == 0 || js_strcmp(prop, "blur") == 0) return jv_builtin(BI_EL_FOCUS, (s16)dn);
        if (js_strcmp(prop, "getContext") == 0)           return jv_builtin(BI_EL_GET_CTX, (s16)dn);

        /* Reflected common attributes (`href`, `src`, `alt`, `title`, `type`, `name`, `placeholder`) */
        const char *av = dom_attr_get(vm->doc, dn, prop);
        if (av) return js_mk_cstr(vm, av);
        return jv_undef();
    }

    return jv_undef();
}

static inline struct js_val js_prop_get_ref(struct js_vm *vm, struct js_val obj, u32 prop_ref)
{
    if (obj.type == JV_OBJ && obj.u.idx >= 0 && obj.u.idx < vm->obj_count &&
        vm->objs[obj.u.idx].kind != JOBJ_ARRAY) {
        int found = 0;
        struct js_val v = js_obj_get_ref(vm, obj.u.idx, prop_ref, &found);
        if (found) return v;
    }
    return js_prop_get(vm, obj, js_get_str(vm, prop_ref));
}

static void js_prop_set(struct js_vm *vm, struct js_val obj, const char *prop, struct js_val val)
{
    if (!prop) return;

    if (obj.type == JV_OBJ && obj.u.idx >= 0 && obj.u.idx < vm->obj_count) {
        s32 oidx = obj.u.idx;
        struct js_obj *o = &vm->objs[oidx];
        if (o->kind == JOBJ_ARRAY) {
            if (js_strcmp(prop, "length") == 0) {
                s32 nl = js_to_int32(vm, val);
                if (nl >= 0) {
                    if (nl > o->arr_len && nl < 16384 && nl > (s32)o->pad)
                        js_arr_set_idx(vm, oidx, nl - 1, jv_undef());
                    else if (nl > o->arr_len && o->env_idx >= 0 && nl <= (s32)o->pad)
                        js_memset(&vm->arr_elems[o->env_idx + o->arr_len], 0, (u32)(nl - o->arr_len) * sizeof(struct js_val));
                    o->arr_len = nl;
                }
                return;
            }
            if (js_isdigit((u8)prop[0])) {
                int ok = 0;
                s32 ai = (s32)s64_div(js_parse_num_str(prop, js_strlen(prop), 10, &ok), JS_SCALE);
                if (ok && ai >= 0) { js_arr_set_idx(vm, oidx, ai, val); return; }
            }
        }
        /* O(1) `window.location.href = url` check */
        if (oidx == vm->location_obj && js_strcmp(prop, "href") == 0 && vm->nav_fn) {
            char ubuf[512];
            js_val_to_cstr(vm, val, ubuf, sizeof(ubuf));
            vm->nav_fn(vm->nav_ctx, ubuf);
        }
        js_obj_set_key(vm, oidx, prop, val);
        return;
    }

    if (obj.type == JV_DOM_STYLE && vm->doc) {
        char vbuf[160];
        js_val_to_cstr(vm, val, vbuf, sizeof(vbuf));
        if (js_strcmp(prop, "cssText") == 0) {
            dom_attr_set(vm->doc, obj.bound_id, "style", vbuf);
        } else {
            char kebab[64];
            camel_to_kebab(prop, kebab, sizeof(kebab));
            dom_style_set_prop(vm->doc, obj.bound_id, kebab, vbuf);
        }
        return;
    }

    if (obj.type == JV_DOM_DATASET && vm->doc) {
        char attr_name[80], vbuf[160];
        js_memcpy(attr_name, "data-", 5);
        camel_to_kebab(prop, attr_name + 5, sizeof(attr_name) - 5);
        js_val_to_cstr(vm, val, vbuf, sizeof(vbuf));
        dom_attr_set(vm->doc, obj.bound_id, attr_name, vbuf);
        return;
    }

    if (obj.type == JV_CANVAS_CTX && vm->ls) {
        int slot = obj.bound_id;
        if (slot < 0 || slot >= CSS_MAX_CANVASES) return;
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[slot];
        char sbuf[96];
        js_val_to_cstr(vm, val, sbuf, sizeof(sbuf));
        if (js_strcmp(prop, "fillStyle") == 0) {
            u16 c = css_parse_color(sbuf, js_strlen(sbuf), c2->fill_col);
            if (c != CSS_COLOR_NONE) c2->fill_col = c;
        } else if (js_strcmp(prop, "strokeStyle") == 0) {
            u16 c = css_parse_color(sbuf, js_strlen(sbuf), c2->stroke_col);
            if (c != CSS_COLOR_NONE) c2->stroke_col = c;
        } else if (js_strcmp(prop, "lineWidth") == 0) {
            int lw = js_to_int32(vm, val);
            c2->line_width = (u8)(lw < 1 ? 1 : (lw > 16 ? 16 : lw));
        } else if (js_strcmp(prop, "font") == 0) {
            c2->font_bold = 0; c2->font_mono = 0;
            for (int i = 0; sbuf[i]; i++) {
                if (js_strncasecmp(sbuf + i, "bold", 4) == 0) c2->font_bold = 1;
                if (js_strncasecmp(sbuf + i, "mono", 4) == 0) c2->font_mono = 1;
                if (js_isdigit((u8)sbuf[i])) {
                    int px = 0;
                    while (js_isdigit((u8)sbuf[i]) && px < 100) { px = px * 10 + (sbuf[i] - '0'); i++; }
                    if (px >= 8 && px <= 48) c2->font_px = (u8)px;
                }
            }
        }
        if (vm->doc) vm->doc->dirty_gen++;
        return;
    }

    if (obj.type == JV_DOM_NODE && vm->doc) {
        int dn = obj.u.idx;
        if (prop[0] == 'o' && prop[1] == 'n' && prop[2]) {
            js_add_listener(vm, dn, prop + 2, val, 1);
            return;
        }
        if (dn == -2) { /* window */
            if (js_strcmp(prop, "location") == 0 && vm->nav_fn) {
                char ubuf[512];
                js_val_to_cstr(vm, val, ubuf, sizeof(ubuf));
                vm->nav_fn(vm->nav_ctx, ubuf);
                return;
            }
            u32 kref = js_code_intern(vm, prop, js_strlen(prop));
            if (kref) js_env_define(vm, vm->global_env, kref, val, 1, 0);
            return;
        }
        if (dn == -1) { /* document */
            char sbuf[512];
            js_val_to_cstr(vm, val, sbuf, sizeof(sbuf));
            if (js_strcmp(prop, "title") == 0) {
                int l = js_strlen(sbuf);
                if (l >= (int)sizeof(vm->doc->title)) l = (int)sizeof(vm->doc->title) - 1;
                js_memcpy(vm->doc->title, sbuf, (u32)l);
                vm->doc->title[l] = 0;
            } else if (js_strcmp(prop, "cookie") == 0) {
                web_cookie_set(vm->doc->base_url, sbuf);
            } else if (js_strcmp(prop, "location") == 0 && vm->nav_fn) {
                vm->nav_fn(vm->nav_ctx, sbuf);
            }
            return;
        }
        if (dn <= 0 || (u32)dn >= vm->doc->node_count) return;
        struct dom_node *n = &vm->doc->nodes[dn];
        char sbuf[2048];
        js_val_to_cstr(vm, val, sbuf, sizeof(sbuf));

        if (js_strcmp(prop, "textContent") == 0 || js_strcmp(prop, "innerText") == 0) {
            dom_set_text_content(vm->doc, dn, sbuf);
        } else if (js_strcmp(prop, "innerHTML") == 0) {
            dom_set_inner_html(vm->doc, dn, sbuf);
        } else if (js_strcmp(prop, "value") == 0) {
            dom_set_input_value(vm->doc, dn, sbuf);
        } else if (js_strcmp(prop, "id") == 0) {
            dom_attr_set(vm->doc, dn, "id", sbuf);
        } else if (js_strcmp(prop, "className") == 0) {
            dom_attr_set(vm->doc, dn, "class", sbuf);
        } else if (js_strcmp(prop, "checked") == 0) {
            if (js_to_bool(vm, val)) n->flags |= DOM_F_CHECKED; else n->flags &= (u8)~DOM_F_CHECKED;
            vm->doc->dirty_gen++;
        } else if (js_strcmp(prop, "disabled") == 0) {
            if (js_to_bool(vm, val)) n->flags |= DOM_F_DISABLED; else n->flags &= (u8)~DOM_F_DISABLED;
            vm->doc->dirty_gen++;
        } else if (js_strcmp(prop, "hidden") == 0) {
            if (js_to_bool(vm, val)) n->flags |= DOM_F_HIDDEN; else n->flags &= (u8)~DOM_F_HIDDEN;
            vm->doc->dirty_gen++;
        } else if (js_strcmp(prop, "open") == 0) {
            if (js_to_bool(vm, val)) n->flags |= DOM_F_OPEN; else n->flags &= (u8)~DOM_F_OPEN;
            vm->doc->dirty_gen++;
        } else if (js_strcmp(prop, "selectedIndex") == 0) {
            n->selected_idx = (s16)js_to_int32(vm, val);
            vm->doc->dirty_gen++;
        } else {
            dom_attr_set(vm->doc, dn, prop, sbuf);
        }
    }
}

static inline void js_prop_set_ref(struct js_vm *vm, struct js_val obj, u32 prop_ref, struct js_val val)
{
    if (obj.type == JV_OBJ && obj.u.idx >= 0 && obj.u.idx < vm->obj_count &&
        vm->objs[obj.u.idx].kind != JOBJ_ARRAY && obj.u.idx != vm->location_obj) {
        js_obj_set_ref(vm, obj.u.idx, prop_ref, val);
        return;
    }
    js_prop_set(vm, obj, js_get_str(vm, prop_ref), val);
}

static void usp_decode_comp(const char *in, int len, char *out, int cap)
{
    int o = 0;
    for (int i = 0; i < len && o + 1 < cap; i++) {
        if (in[i] == '+') out[o++] = ' ';
        else if (in[i] == '%' && i + 2 < len && hex_val(in[i + 1]) >= 0 && hex_val(in[i + 2]) >= 0) {
            out[o++] = (char)((hex_val(in[i + 1]) << 4) | hex_val(in[i + 2]));
            i += 2;
        } else out[o++] = in[i];
    }
    out[o] = 0;
}

static void usp_parse_query(struct js_vm *vm, s32 karr, s32 varr, const char *qs)
{
    if (!qs || karr < 0 || varr < 0) return;
    int i = 0;
    if (qs[0] == '?') i = 1;
    while (qs[i]) {
        if (qs[i] == '&') { i++; continue; }
        int s = i, eq = -1;
        while (qs[i] && qs[i] != '&') {
            if (qs[i] == '=' && eq < 0) eq = i;
            i++;
        }
        char kb[128], vb[256];
        if (eq >= 0) {
            usp_decode_comp(qs + s, eq - s, kb, sizeof(kb));
            usp_decode_comp(qs + eq + 1, i - (eq + 1), vb, sizeof(vb));
        } else {
            usp_decode_comp(qs + s, i - s, kb, sizeof(kb));
            vb[0] = 0;
        }
        s32 idx = vm->objs[karr].arr_len;
        js_arr_set_idx(vm, karr, idx, js_mk_cstr(vm, kb));
        js_arr_set_idx(vm, varr, idx, js_mk_cstr(vm, vb));
    }
}

static void arr_flatten_into(struct js_vm *vm, s32 src_arr, int depth, s32 dst_arr)
{
    s32 l = vm->objs[src_arr].arr_len;
    for (s32 i = 0; i < l; i++) {
        struct js_val el = js_arr_get_idx(vm, src_arr, i);
        if (depth > 0 && el.type == JV_OBJ && el.u.idx >= 0 && vm->objs[el.u.idx].kind == JOBJ_ARRAY) {
            arr_flatten_into(vm, el.u.idx, depth - 1, dst_arr);
        } else {
            js_arr_set_idx(vm, dst_arr, vm->objs[dst_arr].arr_len, el);
        }
    }
}

/* ---- Built-in C Function Dispatcher ---- */

static struct js_val js_exec_builtin(struct js_vm *vm, u8 bid, s16 bound, struct js_val this_val,
                                     int argc, const struct js_val *argv)
{
    struct js_val a0 = argc > 0 ? argv[0] : jv_undef();
    struct js_val a1 = argc > 1 ? argv[1] : jv_undef();
    struct js_val a2 = argc > 2 ? argv[2] : jv_undef();

    switch (bid) {
    case BI_NOP:
        return jv_undef();

    case BI_CON_LOG:
    case BI_CON_WARN:
    case BI_CON_ERR: {
        char line[JS_CONSOLE_COLS];
        int pos = 0;
        for (int i = 0; i < argc && pos + 2 < (int)sizeof(line); i++) {
            if (i > 0) line[pos++] = ' ';
            pos += js_val_to_cstr(vm, argv[i], line + pos, (int)sizeof(line) - pos);
        }
        line[pos] = 0;
        u8 lvl = (bid == BI_CON_ERR) ? 2 : (bid == BI_CON_WARN ? 1 : 0);
        js_console_append(vm, lvl, line);
        return jv_undef();
    }
    case BI_CON_CLEAR:
        vm->con_count = 0;
        return jv_undef();

    case BI_ALERT:
        js_val_to_cstr(vm, a0, vm->alert_msg, sizeof(vm->alert_msg));
        js_console_append(vm, 1, vm->alert_msg);
        return jv_undef();

    case BI_CONFIRM:
        return jv_bool(1);

    case BI_PARSE_INT: {
        char s[128];
        int l = js_val_to_cstr(vm, a0, s, sizeof(s));
        int rad = argc > 1 ? js_to_int32(vm, a1) : 0;
        int ok = 0;
        s64 n = js_parse_num_str(s, l, rad, &ok);
        if (!ok) return jv_nan();
        return jv_num(s64_div(n, JS_SCALE) * JS_SCALE);
    }
    case BI_PARSE_FLOAT:
    case BI_NUM_CAST: {
        if (argc == 0) return jv_int(0);
        int nan = 0;
        s64 n = js_to_num(vm, a0, &nan);
        return nan ? jv_nan() : jv_num(n);
    }
    case BI_IS_NAN: {
        int nan = 0;
        js_to_num(vm, a0, &nan);
        return jv_bool(nan);
    }
    case BI_IS_FINITE: {
        int nan = 0;
        s64 n = js_to_num(vm, a0, &nan);
        return jv_bool(!nan && n < 0x3FFFFFFFFFFFFFF0LL && n > -0x3FFFFFFFFFFFFFF0LL);
    }
    case BI_IS_INTEGER: {
        if (a0.type != JV_NUM) return jv_bool(0);
        return jv_bool(s64_mod(a0.u.num, JS_SCALE) == 0);
    }
    case BI_STR_CAST:
        if (this_val.type == JV_NUM || this_val.type == JV_BOOL || this_val.type == JV_STR)
            return js_to_str_val(vm, this_val);
        return argc == 0 ? js_mk_cstr(vm, "") : js_to_str_val(vm, a0);
    case BI_BOOL_CAST:
        return jv_bool(js_to_bool(vm, a0));

    case BI_EVAL: {
        if (a0.type != JV_STR) return a0;
        const char *code = js_get_str(vm, a0.u.str_ref);
        u32 tend = 0;
        u32 tstart = js_tokenize(vm, code, (u32)js_strlen(code), &tend);
        s16 prog = js_parse_program(vm, tstart, tend);
        if (prog < 0) return jv_undef();
        struct exec_ctx sub = {vm->global_env, jv_dom(-2), FLOW_NONE, jv_undef(), 0};
        struct js_val last = jv_undef();
        for (s16 lnk = vm->ast[prog].a; lnk >= 0 && !sub.flow; lnk = vm->ast[lnk].b) {
            s16 st = vm->ast[lnk].a;
            if (st >= 0 && vm->ast[st].kind == AST_EXPR_STMT)
                last = eval_node(vm, &sub, vm->ast[st].a);
            else
                exec_node(vm, &sub, st);
        }
        return last;
    }

    case BI_ENC_URI: {
        char in[256], out[512];
        js_val_to_cstr(vm, a0, in, sizeof(in));
        web_url_encode(in, out, sizeof(out), 0);
        return js_mk_cstr(vm, out);
    }
    case BI_DEC_URI: {
        char in[512], out[512];
        int l = js_val_to_cstr(vm, a0, in, sizeof(in));
        int o = 0;
        for (int i = 0; i < l && o + 1 < (int)sizeof(out); i++) {
            if (in[i] == '%' && i + 2 < l && hex_val(in[i + 1]) >= 0 && hex_val(in[i + 2]) >= 0) {
                out[o++] = (char)((hex_val(in[i + 1]) << 4) | hex_val(in[i + 2]));
                i += 2;
            } else out[o++] = in[i];
        }
        out[o] = 0;
        return js_mk_str(vm, out, o);
    }

    case BI_SET_TIMEOUT:
    case BI_SET_INTERVAL:
    case BI_RAF: {
        u32 delay = (bid == BI_RAF) ? 16u : (u32)(argc > 1 && js_to_int32(vm, a1) > 0 ? js_to_int32(vm, a1) : 4);
        for (int i = 0; i < JS_MAX_TIMERS; i++) {
            if (i >= vm->timer_hwm || !vm->timers[i].used) {
                if (i >= vm->timer_hwm) vm->timer_hwm = i + 1;
                u16 tid = ++vm->next_timer_id;
                if (!tid) tid = ++vm->next_timer_id;
                vm->timers[i].used = 1;
                vm->timers[i].is_interval = (bid == BI_SET_INTERVAL) ? 1 : 0;
                vm->timers[i].id = tid;
                vm->timers[i].interval_ms = delay;
                vm->timers[i].due_ms = vm->last_tick_ms + delay;
                vm->timers[i].fn = a0;
                return jv_int(tid);
            }
        }
        return jv_int(0);
    }
    case BI_CLEAR_TIMER: {
        int tid = js_to_int32(vm, a0);
        for (int i = 0; i < vm->timer_hwm; i++) {
            if (vm->timers[i].used && vm->timers[i].id == tid) vm->timers[i].used = 0;
        }
        return jv_undef();
    }

    case BI_SCROLL_TO:
        vm->req_scroll_x = js_to_int32(vm, a0);
        vm->req_scroll_y = js_to_int32(vm, a1);
        vm->scroll_req_pending = 1;
        return jv_undef();
    case BI_SCROLL_BY:
        vm->req_scroll_x = vm->scroll_x + js_to_int32(vm, a0);
        vm->req_scroll_y = vm->scroll_y + js_to_int32(vm, a1);
        vm->scroll_req_pending = 1;
        return jv_undef();

    case BI_GET_COMP_STYLE:
        if (a0.type == JV_DOM_NODE && a0.u.idx > 0) {
            struct js_val sv = {JV_DOM_STYLE, 0, (s16)a0.u.idx, {0}};
            return sv;
        }
        return jv_undef();

    case BI_DATE_NOW: {
#ifdef WEB_HOST
        return jv_num(1795820000000LL * JS_SCALE);
#else
        u32 utc = net_clock_utc();
        s64 ms = utc ? ((s64)utc * 1000LL + (s64)((u32)now_ms() % 1000u)) : (s64)(u32)now_ms();
        return jv_num(ms * JS_SCALE);
#endif
    }

    /* Math.* */
    case BI_MATH_ABS:   { s64 n = js_to_num(vm, a0, 0); return jv_num(n < 0 ? -n : n); }
    case BI_MATH_SIGN:  { s64 n = js_to_num(vm, a0, 0); return jv_int(n > 0 ? 1 : (n < 0 ? -1 : 0)); }
    case BI_MATH_MIN: {
        if (argc == 0) return jv_int(0);
        s64 best = js_to_num(vm, a0, 0);
        for (int i = 1; i < argc; i++) { s64 v = js_to_num(vm, argv[i], 0); if (v < best) best = v; }
        return jv_num(best);
    }
    case BI_MATH_MAX: {
        if (argc == 0) return jv_int(0);
        s64 best = js_to_num(vm, a0, 0);
        for (int i = 1; i < argc; i++) { s64 v = js_to_num(vm, argv[i], 0); if (v > best) best = v; }
        return jv_num(best);
    }
    case BI_MATH_FLOOR: {
        s64 n = js_to_num(vm, a0, 0);
        s64 q = s64_div(n, JS_SCALE);
        if (n < 0 && s64_mod(n, JS_SCALE) != 0) q--;
        return jv_num(q * JS_SCALE);
    }
    case BI_MATH_CEIL: {
        s64 n = js_to_num(vm, a0, 0);
        s64 q = s64_div(n, JS_SCALE);
        if (n > 0 && s64_mod(n, JS_SCALE) != 0) q++;
        return jv_num(q * JS_SCALE);
    }
    case BI_MATH_ROUND: {
        s64 n = js_to_num(vm, a0, 0);
        s64 q = s64_div(n + (n >= 0 ? 5000 : -5000), JS_SCALE);
        return jv_num(q * JS_SCALE);
    }
    case BI_MATH_SQRT:  return jv_num(fp_sqrt(js_to_num(vm, a0, 0)));
    case BI_MATH_SIN:   return jv_num(fp_sin(js_to_num(vm, a0, 0)));
    case BI_MATH_COS:   return jv_num(fp_cos(js_to_num(vm, a0, 0)));
    case BI_MATH_POW: {
        s64 base = js_to_num(vm, a0, 0);
        int exp = js_to_int32(vm, a1);
        if (exp == 0) return jv_int(1);
        int neg_e = exp < 0;
        if (neg_e) exp = -exp;
        s64 acc = JS_SCALE;
        for (int i = 0; i < exp && i < 32; i++) acc = fp_mul(acc, base);
        return jv_num(neg_e ? fp_div(JS_SCALE, acc) : acc);
    }
    case BI_MATH_RAND: {
        vm->rng_state = vm->rng_state * 1664525u + 1013904223u;
        return jv_num((s64)((vm->rng_state >> 8) % (u32)JS_SCALE));
    }
    case BI_MATH_HYPOT: {
        s64 sum_sq = 0;
        for (int i = 0; i < argc; i++) {
            s64 v = js_to_num(vm, argv[i], 0);
            sum_sq += fp_mul(v, v);
        }
        return jv_num(fp_sqrt(sum_sq));
    }

    /* JSON & Object & Array statics */
    case BI_JSON_PARSE: {
        const char *s = (a0.type == JV_STR) ? js_get_str(vm, a0.u.str_ref)
                      : (js_val_to_cstr(vm, a0, vm->json_scratch, sizeof(vm->json_scratch)), vm->json_scratch);
        struct json_p jp = {vm, s, 0, js_strlen(s)};
        return json_parse_val(&jp, 0);
    }
    case BI_JSON_STRINGIFY: {
        int l = json_stringify_into(vm, a0, vm->json_scratch, sizeof(vm->json_scratch), 0);
        return js_mk_str(vm, vm->json_scratch, l);
    }
    case BI_OBJ_KEYS:
    case BI_OBJ_VALUES:
    case BI_OBJ_ENTRIES: {
        s32 arr = js_alloc_obj(vm, JOBJ_ARRAY);
        if (arr < 0) return jv_null();
        if (a0.type == JV_OBJ && a0.u.idx >= 0 && a0.u.idx < vm->obj_count) {
            s32 ai = 0;
            for (s32 p = vm->objs[a0.u.idx].first_prop; p >= 0; p = vm->props[p].next_prop) {
                if ((vm->props[p].key_ref & 0xC0000000u) == 0xC0000000u) continue;
                struct js_val item;
                if (bid == BI_OBJ_KEYS) {
                    item = js_mk_cstr(vm, js_get_str(vm, vm->props[p].key_ref));
                } else if (bid == BI_OBJ_VALUES) {
                    item = vm->props[p].val;
                } else {
                    s32 pair = js_alloc_obj(vm, JOBJ_ARRAY);
                    if (pair >= 0) {
                        js_arr_set_idx(vm, pair, 0, js_mk_cstr(vm, js_get_str(vm, vm->props[p].key_ref)));
                        js_arr_set_idx(vm, pair, 1, vm->props[p].val);
                    }
                    item = jv_undef(); item.type = JV_OBJ; item.u.idx = pair;
                }
                js_arr_set_idx(vm, arr, ai++, item);
            }
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = arr; return rv;
    }
    case BI_OBJ_FROM_ENTRIES: {
        s32 o = js_alloc_obj(vm, JOBJ_PLAIN);
        if (o < 0) return jv_null();
        if (a0.type == JV_OBJ && a0.u.idx >= 0 && vm->objs[a0.u.idx].kind == JOBJ_ARRAY) {
            s32 l = vm->objs[a0.u.idx].arr_len;
            for (s32 i = 0; i < l; i++) {
                struct js_val pr = js_arr_get_idx(vm, a0.u.idx, i);
                if (pr.type == JV_OBJ && pr.u.idx >= 0 && vm->objs[pr.u.idx].kind == JOBJ_ARRAY) {
                    char kb[128];
                    js_val_to_cstr(vm, js_arr_get_idx(vm, pr.u.idx, 0), kb, sizeof(kb));
                    js_obj_set_key(vm, o, kb, js_arr_get_idx(vm, pr.u.idx, 1));
                }
            }
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = o; return rv;
    }
    case BI_OBJ_HAS_OWN: {
        if (a0.type != JV_OBJ || a0.u.idx < 0 || a0.u.idx >= vm->obj_count) return jv_bool(0);
        char kb[128]; js_val_to_cstr(vm, a1, kb, sizeof(kb));
        int f = 0; js_obj_get_key(vm, a0.u.idx, kb, &f);
        return jv_bool(f);
    }
    case BI_OBJ_HAS_OWN_PROP: {
        if (bound < 0 || bound >= vm->obj_count) return jv_bool(0);
        char kb[128]; js_val_to_cstr(vm, a0, kb, sizeof(kb));
        int f = 0; js_obj_get_key(vm, bound, kb, &f);
        return jv_bool(f);
    }
    case BI_OBJ_ASSIGN: {
        if (a0.type == JV_OBJ && a0.u.idx >= 0) {
            for (int i = 1; i < argc; i++) {
                if (argv[i].type == JV_OBJ && argv[i].u.idx >= 0) {
                    for (s32 p = vm->objs[argv[i].u.idx].first_prop; p >= 0; p = vm->props[p].next_prop) {
                        if ((vm->props[p].key_ref & 0xC0000000u) != 0xC0000000u)
                            js_obj_set_ref(vm, a0.u.idx, vm->props[p].key_ref, vm->props[p].val);
                    }
                }
            }
        }
        return a0;
    }
    case BI_ARR_IS_ARRAY:
        return jv_bool(a0.type == JV_OBJ && a0.u.idx >= 0 && a0.u.idx < vm->obj_count && vm->objs[a0.u.idx].kind == JOBJ_ARRAY);
    case BI_ARR_FROM: {
        s32 arr = js_alloc_obj(vm, JOBJ_ARRAY);
        if (arr < 0) return jv_null();
        if (a0.type == JV_OBJ && a0.u.idx >= 0 && vm->objs[a0.u.idx].kind == JOBJ_ARRAY) {
            for (s32 i = 0; i < vm->objs[a0.u.idx].arr_len; i++)
                js_arr_set_idx(vm, arr, i, js_arr_get_idx(vm, a0.u.idx, i));
        } else if (a0.type == JV_STR) {
            const char *s = js_get_str(vm, a0.u.str_ref);
            for (int i = 0; s[i]; i++) js_arr_set_idx(vm, arr, i, js_mk_str(vm, s + i, 1));
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = arr; return rv;
    }
    case BI_STR_FROM_CHAR: {
        char out[64]; int n = 0;
        for (int i = 0; i < argc && n + 1 < (int)sizeof(out); i++)
            out[n++] = (char)(js_to_int32(vm, argv[i]) & 0xFF);
        return js_mk_str(vm, out, n);
    }

    /* localStorage */
    case BI_LS_GET: {
        char k[64]; js_val_to_cstr(vm, a0, k, sizeof(k));
        for (int i = 0; i < JS_MAX_STORAGE; i++)
            if (vm->storage[i].used && js_strcmp(vm->storage[i].key, k) == 0)
                return js_mk_cstr(vm, vm->storage[i].val);
        return jv_null();
    }
    case BI_LS_SET: {
        char k[64], v[256];
        js_val_to_cstr(vm, a0, k, sizeof(k));
        js_val_to_cstr(vm, a1, v, sizeof(v));
        for (int i = 0; i < JS_MAX_STORAGE; i++) {
            if (vm->storage[i].used && js_strcmp(vm->storage[i].key, k) == 0) {
                js_memcpy(vm->storage[i].val, v, (u32)js_strlen(v) + 1);
                return jv_undef();
            }
        }
        for (int i = 0; i < JS_MAX_STORAGE; i++) {
            if (!vm->storage[i].used) {
                vm->storage[i].used = 1;
                js_memcpy(vm->storage[i].key, k, (u32)js_strlen(k) + 1);
                js_memcpy(vm->storage[i].val, v, (u32)js_strlen(v) + 1);
                return jv_undef();
            }
        }
        return jv_undef();
    }
    case BI_LS_REM: {
        char k[64]; js_val_to_cstr(vm, a0, k, sizeof(k));
        for (int i = 0; i < JS_MAX_STORAGE; i++)
            if (vm->storage[i].used && js_strcmp(vm->storage[i].key, k) == 0) vm->storage[i].used = 0;
        return jv_undef();
    }
    case BI_LS_CLEAR:
        for (int i = 0; i < JS_MAX_STORAGE; i++) vm->storage[i].used = 0;
        return jv_undef();

    /* String.prototype methods */
    case BI_STR_SLICE:
    case BI_STR_SUBSTR: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int sl = js_strlen(s);
        int st = argc > 0 ? js_to_int32(vm, a0) : 0;
        int en = argc > 1 ? js_to_int32(vm, a1) : sl;
        if (st < 0) st = (bid == BI_STR_SLICE) ? (sl + st < 0 ? 0 : sl + st) : 0;
        if (en < 0) en = (bid == BI_STR_SLICE) ? (sl + en < 0 ? 0 : sl + en) : 0;
        if (st > sl) st = sl;
        if (en > sl) en = sl;
        if (en < st) { if (bid == BI_STR_SUBSTR) { int t = st; st = en; en = t; } else en = st; }
        return js_mk_str(vm, s + st, en - st);
    }
    case BI_STR_INDEXOF:
    case BI_STR_LASTINDEXOF:
    case BI_STR_INCLUDES:
    case BI_STR_STARTS:
    case BI_STR_ENDS: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        char needle[256];
        int nl = js_val_to_cstr(vm, a0, needle, sizeof(needle));
        int sl = js_strlen(s);
        if (bid == BI_STR_STARTS) return jv_bool(sl >= nl && js_strncmp(s, needle, nl) == 0);
        if (bid == BI_STR_ENDS)   return jv_bool(sl >= nl && js_strncmp(s + sl - nl, needle, nl) == 0);
        int found = -1;
        if (nl == 0) found = 0;
        else if (sl >= nl) {
            int from = (argc > 1 && bid == BI_STR_INDEXOF) ? js_to_int32(vm, a1) : 0;
            if (from < 0) from = 0;
            for (int i = from; i <= sl - nl; i++) {
                if (js_strncmp(s + i, needle, nl) == 0) {
                    found = i;
                    if (bid != BI_STR_LASTINDEXOF) break;
                }
            }
        }
        return (bid == BI_STR_INCLUDES) ? jv_bool(found >= 0) : jv_int(found);
    }
    case BI_STR_LOWER:
    case BI_STR_UPPER: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        char buf[1024]; int i = 0;
        for (; s[i] && i + 1 < (int)sizeof(buf); i++)
            buf[i] = (char)(bid == BI_STR_LOWER ? js_tolower((u8)s[i]) : js_toupper((u8)s[i]));
        return js_mk_str(vm, buf, i);
    }
    case BI_STR_TRIM:
    case BI_STR_TRIM_START:
    case BI_STR_TRIM_END: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int a = 0, b = js_strlen(s);
        if (bid != BI_STR_TRIM_END)   while (a < b && js_isspace((u8)s[a])) a++;
        if (bid != BI_STR_TRIM_START) while (b > a && js_isspace((u8)s[b - 1])) b--;
        return js_mk_str(vm, s + a, b - a);
    }
    case BI_STR_PAD_START:
    case BI_STR_PAD_END: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int sl = js_strlen(s);
        int target = js_to_int32(vm, a0);
        if (target <= sl) return sv;
        if (target > 1020) target = 1020;
        char pad[64];
        int pl = (argc > 1 && a1.type != JV_UNDEF) ? js_val_to_cstr(vm, a1, pad, sizeof(pad)) : 1;
        if (argc <= 1 || a1.type == JV_UNDEF) { pad[0] = ' '; pad[1] = 0; }
        if (pl <= 0) return sv;
        int need = target - sl;
        char out[1024];
        int o = 0;
        if (bid == BI_STR_PAD_END) { js_memcpy(out, s, (u32)sl); o += sl; }
        for (int k = 0; k < need; k++) out[o++] = pad[k % pl];
        if (bid == BI_STR_PAD_START) { js_memcpy(out + o, s, (u32)sl); o += sl; }
        return js_mk_str(vm, out, o);
    }
    case BI_STR_AT: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int sl = js_strlen(s), idx = js_to_int32(vm, a0);
        if (idx < 0) idx += sl;
        return (idx >= 0 && idx < sl) ? js_mk_str(vm, s + idx, 1) : jv_undef();
    }
    case BI_STR_SPLIT: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int sl = js_strlen(s);
        char sep[64]; int sepl = argc > 0 ? js_val_to_cstr(vm, a0, sep, sizeof(sep)) : -1;
        s32 arr = js_alloc_obj(vm, JOBJ_ARRAY);
        if (arr < 0) return jv_null();
        if (sepl < 0) { js_arr_set_idx(vm, arr, 0, sv); }
        else if (sepl == 0) {
            for (int i = 0; i < sl; i++) js_arr_set_idx(vm, arr, i, js_mk_str(vm, s + i, 1));
        } else {
            s32 ai = 0; int p = 0;
            while (p <= sl) {
                int match = -1;
                for (int k = p; k <= sl - sepl; k++) {
                    if (js_strncmp(s + k, sep, sepl) == 0) { match = k; break; }
                }
                if (match < 0) { js_arr_set_idx(vm, arr, ai++, js_mk_str(vm, s + p, sl - p)); break; }
                js_arr_set_idx(vm, arr, ai++, js_mk_str(vm, s + p, match - p));
                p = match + sepl;
            }
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = arr; return rv;
    }
    case BI_STR_REPLACE: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        char pat[128], rep[256], out[1024];
        int pl = js_val_to_cstr(vm, a0, pat, sizeof(pat));
        int rl = js_val_to_cstr(vm, a1, rep, sizeof(rep));
        int sl = js_strlen(s), o = 0, i = 0;
        while (i < sl && o + 1 < (int)sizeof(out)) {
            if (pl > 0 && i + pl <= sl && js_strncmp(s + i, pat, pl) == 0) {
                for (int k = 0; k < rl && o + 1 < (int)sizeof(out); k++) out[o++] = rep[k];
                i += pl;
            } else out[o++] = s[i++];
        }
        return js_mk_str(vm, out, o);
    }
    case BI_STR_CHARAT: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int idx = js_to_int32(vm, a0), sl = js_strlen(s);
        return (idx >= 0 && idx < sl) ? js_mk_str(vm, s + idx, 1) : js_mk_cstr(vm, "");
    }
    case BI_STR_CHARCODE: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int idx = js_to_int32(vm, a0), sl = js_strlen(s);
        return (idx >= 0 && idx < sl) ? jv_int((u8)s[idx]) : jv_nan();
    }
    case BI_STR_REPEAT: {
        struct js_val sv = js_to_str_val(vm, this_val);
        const char *s = js_get_str(vm, sv.u.str_ref);
        int sl = js_strlen(s), cnt = js_to_int32(vm, a0);
        char out[1024]; int o = 0;
        for (int c = 0; c < cnt && o + sl < (int)sizeof(out); c++) {
            js_memcpy(out + o, s, (u32)sl); o += sl;
        }
        return js_mk_str(vm, out, o);
    }

    /* Array.prototype methods */
    case BI_ARR_PUSH: {
        for (int i = 0; i < argc; i++) js_arr_set_idx(vm, bound, vm->objs[bound].arr_len, argv[i]);
        return jv_int(vm->objs[bound].arr_len);
    }
    case BI_ARR_POP: {
        s32 l = vm->objs[bound].arr_len;
        if (l <= 0) return jv_undef();
        struct js_val v = js_arr_get_idx(vm, bound, l - 1);
        vm->objs[bound].arr_len = l - 1;
        return v;
    }
    case BI_ARR_SHIFT: {
        s32 l = vm->objs[bound].arr_len;
        if (l <= 0) return jv_undef();
        struct js_val v = js_arr_get_idx(vm, bound, 0);
        for (s32 i = 1; i < l; i++) js_arr_set_idx(vm, bound, i - 1, js_arr_get_idx(vm, bound, i));
        vm->objs[bound].arr_len = l - 1;
        return v;
    }
    case BI_ARR_UNSHIFT: {
        s32 l = vm->objs[bound].arr_len;
        for (s32 i = l - 1; i >= 0; i--) js_arr_set_idx(vm, bound, i + argc, js_arr_get_idx(vm, bound, i));
        for (int i = 0; i < argc; i++) js_arr_set_idx(vm, bound, i, argv[i]);
        return jv_int(vm->objs[bound].arr_len);
    }
    case BI_ARR_SLICE: {
        s32 l = vm->objs[bound].arr_len;
        s32 st = argc > 0 ? js_to_int32(vm, a0) : 0;
        s32 en = argc > 1 ? js_to_int32(vm, a1) : l;
        if (st < 0) st = l + st < 0 ? 0 : l + st;
        if (en < 0) en = l + en < 0 ? 0 : l + en;
        if (en > l) en = l;
        s32 out_a = js_alloc_obj(vm, JOBJ_ARRAY);
        if (out_a < 0) return jv_null();
        for (s32 i = st, o = 0; i < en; i++, o++) js_arr_set_idx(vm, out_a, o, js_arr_get_idx(vm, bound, i));
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = out_a; return rv;
    }
    case BI_ARR_SPLICE: {
        s32 l = vm->objs[bound].arr_len;
        s32 st = argc > 0 ? js_to_int32(vm, a0) : 0;
        if (st < 0) st = l + st < 0 ? 0 : l + st;
        if (st > l) st = l;
        s32 del = argc > 1 ? js_to_int32(vm, a1) : (l - st);
        if (del < 0) del = 0;
        if (st + del > l) del = l - st;
        s32 rem_a = js_alloc_obj(vm, JOBJ_ARRAY);
        for (s32 i = 0; i < del && rem_a >= 0; i++)
            js_arr_set_idx(vm, rem_a, i, js_arr_get_idx(vm, bound, st + i));
        int ins = argc > 2 ? argc - 2 : 0;
        s32 tail = l - (st + del);
        struct js_val tmp_tail[128];
        if (tail > 128) tail = 128;
        for (s32 i = 0; i < tail; i++) tmp_tail[i] = js_arr_get_idx(vm, bound, st + del + i);
        for (int i = 0; i < ins; i++) js_arr_set_idx(vm, bound, st + i, argv[2 + i]);
        for (s32 i = 0; i < tail; i++) js_arr_set_idx(vm, bound, st + ins + i, tmp_tail[i]);
        vm->objs[bound].arr_len = st + ins + tail;
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = rem_a; return rv;
    }
    case BI_ARR_INDEXOF:
    case BI_ARR_INCLUDES: {
        s32 l = vm->objs[bound].arr_len, found = -1;
        for (s32 i = 0; i < l; i++) {
            if (js_strict_eq(vm, js_arr_get_idx(vm, bound, i), a0)) { found = i; break; }
        }
        return (bid == BI_ARR_INCLUDES) ? jv_bool(found >= 0) : jv_int(found);
    }
    case BI_ARR_JOIN: {
        char sep[32];
        if (argc > 0 && a0.type != JV_UNDEF) js_val_to_cstr(vm, a0, sep, sizeof(sep));
        else { sep[0] = ','; sep[1] = 0; }
        int sl = js_strlen(sep);
        char out[2048]; int pos = 0;
        s32 l = vm->objs[bound].arr_len;
        for (s32 i = 0; i < l && pos + 8 < (int)sizeof(out); i++) {
            if (i > 0 && pos + sl < (int)sizeof(out)) { js_memcpy(out + pos, sep, (u32)sl); pos += sl; }
            struct js_val it = js_arr_get_idx(vm, bound, i);
            if (it.type != JV_UNDEF && it.type != JV_NULL)
                pos += js_val_to_cstr(vm, it, out + pos, (int)sizeof(out) - pos);
        }
        return js_mk_str(vm, out, pos);
    }
    case BI_ARR_REVERSE: {
        s32 l = vm->objs[bound].arr_len;
        for (s32 i = 0; i < l / 2; i++) {
            struct js_val va = js_arr_get_idx(vm, bound, i);
            struct js_val vb = js_arr_get_idx(vm, bound, l - 1 - i);
            js_arr_set_idx(vm, bound, i, vb);
            js_arr_set_idx(vm, bound, l - 1 - i, va);
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = bound; return rv;
    }
    case BI_ARR_CONCAT: {
        s32 out_a = js_alloc_obj(vm, JOBJ_ARRAY);
        if (out_a < 0) return jv_null();
        s32 o = 0, l = vm->objs[bound].arr_len;
        for (s32 i = 0; i < l; i++) js_arr_set_idx(vm, out_a, o++, js_arr_get_idx(vm, bound, i));
        for (int k = 0; k < argc; k++) {
            if (argv[k].type == JV_OBJ && argv[k].u.idx >= 0 && vm->objs[argv[k].u.idx].kind == JOBJ_ARRAY) {
                s32 kl = vm->objs[argv[k].u.idx].arr_len;
                for (s32 i = 0; i < kl; i++) js_arr_set_idx(vm, out_a, o++, js_arr_get_idx(vm, argv[k].u.idx, i));
            } else {
                js_arr_set_idx(vm, out_a, o++, argv[k]);
            }
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = out_a; return rv;
    }
    case BI_ARR_FOREACH:
    case BI_ARR_MAP:
    case BI_ARR_FILTER:
    case BI_ARR_FIND:
    case BI_ARR_FIND_INDEX:
    case BI_ARR_SOME:
    case BI_ARR_EVERY: {
        s32 l = vm->objs[bound].arr_len;
        s32 out_a = (bid == BI_ARR_MAP || bid == BI_ARR_FILTER) ? js_alloc_obj(vm, JOBJ_ARRAY) : -1;
        s32 out_i = 0;
        struct js_val arr_v = {JV_OBJ, 0, 0, {0}}; arr_v.u.idx = bound;
        for (s32 i = 0; i < l; i++) {
            struct js_val el = js_arr_get_idx(vm, bound, i);
            struct js_val cb_args[3] = {el, jv_int(i), arr_v};
            struct js_val r = js_call_fn(vm, a0, jv_undef(), 3, cb_args);
            if (bid == BI_ARR_MAP && out_a >= 0) js_arr_set_idx(vm, out_a, out_i++, r);
            else if (bid == BI_ARR_FILTER && out_a >= 0 && js_to_bool(vm, r)) js_arr_set_idx(vm, out_a, out_i++, el);
            else if (bid == BI_ARR_FIND && js_to_bool(vm, r)) return el;
            else if (bid == BI_ARR_FIND_INDEX && js_to_bool(vm, r)) return jv_int(i);
            else if (bid == BI_ARR_SOME && js_to_bool(vm, r)) return jv_bool(1);
            else if (bid == BI_ARR_EVERY && !js_to_bool(vm, r)) return jv_bool(0);
        }
        if (bid == BI_ARR_MAP || bid == BI_ARR_FILTER) { struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = out_a; return rv; }
        if (bid == BI_ARR_FIND_INDEX) return jv_int(-1);
        if (bid == BI_ARR_SOME) return jv_bool(0);
        if (bid == BI_ARR_EVERY) return jv_bool(1);
        return jv_undef();
    }
    case BI_ARR_FLAT: {
        int depth = (argc > 0 && a0.type != JV_UNDEF) ? js_to_int32(vm, a0) : 1;
        if (depth < 0) depth = 0;
        if (depth > 8) depth = 8;
        s32 out_a = js_alloc_obj(vm, JOBJ_ARRAY);
        if (out_a >= 0) arr_flatten_into(vm, bound, depth, out_a);
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = out_a; return rv;
    }
    case BI_ARR_AT: {
        s32 l = vm->objs[bound].arr_len;
        s32 idx = js_to_int32(vm, a0);
        if (idx < 0) idx += l;
        return (idx >= 0 && idx < l) ? js_arr_get_idx(vm, bound, idx) : jv_undef();
    }
    case BI_ARR_FILL: {
        s32 l = vm->objs[bound].arr_len;
        s32 st = (argc > 1 && a1.type != JV_UNDEF) ? js_to_int32(vm, a1) : 0;
        s32 en = (argc > 2 && a2.type != JV_UNDEF) ? js_to_int32(vm, a2) : l;
        if (st < 0) st = l + st < 0 ? 0 : l + st;
        if (en < 0) en = l + en < 0 ? 0 : l + en;
        if (en > l) en = l;
        for (s32 i = st; i < en; i++) js_arr_set_idx(vm, bound, i, a0);
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = bound; return rv;
    }
    case BI_ARR_SORT: {
        s32 l = vm->objs[bound].arr_len;
        int has_cmp = (argc > 0 && (a0.type == JV_OBJ || a0.type == JV_BUILTIN));
        /* Stable insertion sort (fast on typical UI lists, supports JS comparator callbacks) */
        for (s32 i = 1; i < l && check_budget(vm); i++) {
            struct js_val key_v = js_arr_get_idx(vm, bound, i);
            s32 j = i - 1;
            while (j >= 0 && check_budget(vm)) {
                struct js_val cur_v = js_arr_get_idx(vm, bound, j);
                int gt = 0;
                if (has_cmp) {
                    struct js_val cargs[2] = {cur_v, key_v};
                    s64 cr = js_to_num(vm, js_call_fn(vm, a0, jv_undef(), 2, cargs), 0);
                    gt = (cr > 0);
                } else {
                    char sa[128], sb[128];
                    js_val_to_cstr(vm, cur_v, sa, sizeof(sa));
                    js_val_to_cstr(vm, key_v, sb, sizeof(sb));
                    gt = (js_strcmp(sa, sb) > 0);
                }
                if (!gt) break;
                js_arr_set_idx(vm, bound, j + 1, cur_v);
                j--;
            }
            js_arr_set_idx(vm, bound, j + 1, key_v);
        }
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = bound; return rv;
    }
    case BI_ARR_REDUCE: {
        s32 l = vm->objs[bound].arr_len;
        s32 start_i = 0;
        struct js_val acc = argc > 1 ? a1 : (l > 0 ? (start_i = 1, js_arr_get_idx(vm, bound, 0)) : jv_undef());
        struct js_val arr_v = {JV_OBJ, 0, 0, {0}}; arr_v.u.idx = bound;
        for (s32 i = start_i; i < l; i++) {
            struct js_val cb_args[4] = {acc, js_arr_get_idx(vm, bound, i), jv_int(i), arr_v};
            acc = js_call_fn(vm, a0, jv_undef(), 4, cb_args);
        }
        return acc;
    }

    /* DOM Document & Element Methods */
    case BI_DOC_BY_ID: {
        char id[128]; js_val_to_cstr(vm, a0, id, sizeof(id));
        int found = dom_get_element_by_id(vm->doc, id);
        return found > 0 ? jv_dom(found) : jv_null();
    }
    case BI_DOC_QS: {
        char sel[192]; js_val_to_cstr(vm, a0, sel, sizeof(sel));
        int found = dom_query_selector(vm->doc, bound > 0 ? bound : 0, sel);
        return found > 0 ? jv_dom(found) : jv_null();
    }
    case BI_DOC_QSA:
    case BI_DOC_BY_TAG:
    case BI_DOC_BY_CLASS: {
        char q[192]; js_val_to_cstr(vm, a0, q, sizeof(q));
        char sel[200];
        if (bid == BI_DOC_BY_CLASS) { sel[0] = '.'; js_memcpy(sel + 1, q, (u32)js_strlen(q) + 1); }
        else js_memcpy(sel, q, (u32)js_strlen(q) + 1);
        s16 matches[256];
        int cnt = dom_query_selector_all(vm->doc, bound > 0 ? bound : 0, sel, matches, 256);
        s32 arr = js_alloc_obj(vm, JOBJ_ARRAY);
        for (int i = 0; i < cnt && arr >= 0; i++) js_arr_set_idx(vm, arr, i, jv_dom(matches[i]));
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = arr; return rv;
    }
    case BI_DOC_CREATE_EL: {
        if (bound == -2) { int fg = dom_create_element(vm->doc, "div"); return fg > 0 ? jv_dom(fg) : jv_null(); }
        char tn[48]; js_val_to_cstr(vm, a0, tn, sizeof(tn));
        int el = dom_create_element(vm->doc, tn);
        return el > 0 ? jv_dom(el) : jv_null();
    }
    case BI_DOC_CREATE_TXT: {
        char tx[512]; js_val_to_cstr(vm, a0, tx, sizeof(tx));
        int tn = dom_create_text(vm->doc, tx);
        return tn > 0 ? jv_dom(tn) : jv_null();
    }
    case BI_EL_APPEND: {
        for (int i = 0; i < argc; i++) {
            if (argv[i].type == JV_DOM_NODE && argv[i].u.idx > 0)
                dom_append_child(vm->doc, bound, argv[i].u.idx);
            else if (argv[i].type != JV_UNDEF && argv[i].type != JV_NULL) {
                char tx[256]; js_val_to_cstr(vm, argv[i], tx, sizeof(tx));
                int tn = dom_create_text(vm->doc, tx);
                if (tn > 0) dom_append_child(vm->doc, bound, tn);
            }
        }
        return a0;
    }
    case BI_EL_PREPEND: {
        int ref_first = (vm->doc && bound > 0) ? vm->doc->nodes[bound].first_child : -1;
        for (int i = 0; i < argc; i++) {
            int ch_node = -1;
            if (argv[i].type == JV_DOM_NODE && argv[i].u.idx > 0) ch_node = argv[i].u.idx;
            else if (argv[i].type != JV_UNDEF && argv[i].type != JV_NULL) {
                char tx[256]; js_val_to_cstr(vm, argv[i], tx, sizeof(tx));
                ch_node = dom_create_text(vm->doc, tx);
            }
            if (ch_node > 0) dom_insert_before(vm->doc, bound, ch_node, ref_first);
        }
        return jv_undef();
    }
    case BI_EL_INSERT_ADJ_HTML: {
        if (!vm->doc || bound <= 0 || (u32)bound >= vm->doc->node_count) return jv_undef();
        char where[24], html[2048];
        js_val_to_cstr(vm, a0, where, sizeof(where));
        js_val_to_cstr(vm, a1, html, sizeof(html));
        int tmp = dom_create_element(vm->doc, "div");
        if (tmp <= 0) return jv_undef();
        dom_set_inner_html(vm->doc, tmp, html);
        int par = vm->doc->nodes[bound].parent;
        int orig_first = vm->doc->nodes[bound].first_child;
        int orig_next  = vm->doc->nodes[bound].next_sib;
        while (vm->doc->nodes[tmp].first_child > 0) {
            int c = vm->doc->nodes[tmp].first_child;
            if (js_strncasecmp(where, "beforebegin", 11) == 0 && par >= 0)
                dom_insert_before(vm->doc, par, c, bound);
            else if (js_strncasecmp(where, "afterbegin", 10) == 0)
                dom_insert_before(vm->doc, bound, c, orig_first);
            else if (js_strncasecmp(where, "afterend", 8) == 0 && par >= 0)
                dom_insert_before(vm->doc, par, c, orig_next);
            else
                dom_append_child(vm->doc, bound, c);
        }
        return jv_undef();
    }
    case BI_EL_INSERT_BEFORE: {
        if (a0.type == JV_DOM_NODE && a0.u.idx > 0) {
            int ref = (a1.type == JV_DOM_NODE && a1.u.idx > 0) ? a1.u.idx : -1;
            dom_insert_before(vm->doc, bound, a0.u.idx, ref);
        }
        return a0;
    }
    case BI_EL_REMOVE_CHILD:
        if (a0.type == JV_DOM_NODE && a0.u.idx > 0) dom_remove_node(vm->doc, a0.u.idx);
        return a0;
    case BI_EL_REMOVE:
        dom_remove_node(vm->doc, bound);
        return jv_undef();
    case BI_EL_REPLACE_WITH: {
        if (!vm->doc || bound <= 0 || (u32)bound >= vm->doc->node_count) return jv_undef();
        int par = vm->doc->nodes[bound].parent;
        if (par > 0) {
            for (int i = 0; i < argc; i++) {
                int ch = -1;
                if (argv[i].type == JV_DOM_NODE && argv[i].u.idx > 0) ch = argv[i].u.idx;
                else if (argv[i].type != JV_UNDEF && argv[i].type != JV_NULL) {
                    char tx[256]; js_val_to_cstr(vm, argv[i], tx, sizeof(tx));
                    ch = dom_create_text(vm->doc, tx);
                }
                if (ch > 0) dom_insert_before(vm->doc, par, ch, bound);
            }
        }
        dom_remove_node(vm->doc, bound);
        return jv_undef();
    }
    case BI_EL_TOGGLE_ATTR: {
        char an[64]; js_val_to_cstr(vm, a0, an, sizeof(an));
        int has = dom_attr_has(vm->doc, bound, an);
        int want = (argc > 1) ? js_to_bool(vm, a1) : !has;
        if (want) { if (!has) dom_attr_set(vm->doc, bound, an, ""); return jv_bool(1); }
        if (has) dom_attr_remove(vm->doc, bound, an);
        return jv_bool(0);
    }
    case BI_EL_GET_ATTR: {
        char an[64]; js_val_to_cstr(vm, a0, an, sizeof(an));
        const char *v = dom_attr_get(vm->doc, bound, an);
        return v ? js_mk_cstr(vm, v) : jv_null();
    }
    case BI_EL_SET_ATTR: {
        char an[64], av[512];
        js_val_to_cstr(vm, a0, an, sizeof(an));
        js_val_to_cstr(vm, a1, av, sizeof(av));
        dom_attr_set(vm->doc, bound, an, av);
        return jv_undef();
    }
    case BI_EL_REM_ATTR: {
        char an[64]; js_val_to_cstr(vm, a0, an, sizeof(an));
        dom_attr_remove(vm->doc, bound, an);
        return jv_undef();
    }
    case BI_EL_HAS_ATTR: {
        char an[64]; js_val_to_cstr(vm, a0, an, sizeof(an));
        return jv_bool(dom_attr_has(vm->doc, bound, an));
    }
    case BI_EL_MATCHES: {
        char sel[128]; js_val_to_cstr(vm, a0, sel, sizeof(sel));
        return jv_bool(dom_matches_selector(vm->doc, bound, sel));
    }
    case BI_EL_CLOSEST: {
        char sel[128]; js_val_to_cstr(vm, a0, sel, sizeof(sel));
        for (int cur = bound; cur > 0; cur = vm->doc->nodes[cur].parent) {
            if (dom_matches_selector(vm->doc, cur, sel)) return jv_dom(cur);
        }
        return jv_null();
    }
    case BI_EL_RECT: {
        s32 o = js_alloc_obj(vm, JOBJ_PLAIN);
        if (o < 0 || !vm->doc || bound <= 0 || (u32)bound >= vm->doc->node_count) return jv_null();
        const struct dom_node *n = &vm->doc->nodes[bound];
        int rx = n->box_x - vm->scroll_x, ry = n->box_y - vm->scroll_y;
        js_obj_set_key(vm, o, "x", jv_int(rx));
        js_obj_set_key(vm, o, "left", jv_int(rx));
        js_obj_set_key(vm, o, "y", jv_int(ry));
        js_obj_set_key(vm, o, "top", jv_int(ry));
        js_obj_set_key(vm, o, "width", jv_int(n->box_w));
        js_obj_set_key(vm, o, "height", jv_int(n->box_h));
        js_obj_set_key(vm, o, "right", jv_int(rx + n->box_w));
        js_obj_set_key(vm, o, "bottom", jv_int(ry + n->box_h));
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = o; return rv;
    }
    case BI_EL_CLICK:
        js_dispatch_event(vm, bound, "click", 0, 0, 0, "", 0);
        return jv_undef();
    case BI_EL_FOCUS:
        return jv_undef();
    case BI_EL_ADD_EV: {
        char tp[32]; js_val_to_cstr(vm, a0, tp, sizeof(tp));
        js_add_listener(vm, bound, tp, a1, 0);
        return jv_undef();
    }
    case BI_EL_REM_EV: {
        char tp[32]; js_val_to_cstr(vm, a0, tp, sizeof(tp));
        for (int i = 0; i < vm->listener_hwm; i++) {
            if (vm->listeners[i].used && vm->listeners[i].target_node == bound &&
                js_strncasecmp(vm->listeners[i].type, tp, 23) == 0 &&
                js_strict_eq(vm, vm->listeners[i].fn, a1))
                vm->listeners[i].used = 0;
        }
        return jv_undef();
    }
    case BI_EL_GET_CTX: {
        char kind[16]; js_val_to_cstr(vm, a0, kind, sizeof(kind));
        if (js_strncasecmp(kind, "2d", 2) != 0 || !vm->ls || !vm->doc) return jv_null();
        int slot = css_canvas_ensure(vm->ls, vm->doc, bound, 0, 0);
        if (slot < 0) return jv_null();
        if (!vm->ctx2d_inited[slot]) {
            js_memset(&vm->ctx2d[slot], 0, sizeof(vm->ctx2d[slot]));
            vm->ctx2d[slot].fill_col = CSS_RGB(0, 0, 0);
            vm->ctx2d[slot].stroke_col = CSS_RGB(0, 0, 0);
            vm->ctx2d[slot].line_width = 1;
            vm->ctx2d[slot].font_px = 14;
            vm->ctx2d_inited[slot] = 1;
        }
        struct js_val cv = {JV_CANVAS_CTX, 0, (s16)slot, {0}};
        return cv;
    }

    /* classList & style methods */
    case BI_CL_ADD: {
        for (int i = 0; i < argc; i++) { char c[64]; js_val_to_cstr(vm, argv[i], c, sizeof(c)); dom_class_add(vm->doc, bound, c); }
        return jv_undef();
    }
    case BI_CL_REM: {
        for (int i = 0; i < argc; i++) { char c[64]; js_val_to_cstr(vm, argv[i], c, sizeof(c)); dom_class_remove(vm->doc, bound, c); }
        return jv_undef();
    }
    case BI_CL_TOGGLE: {
        char c[64]; js_val_to_cstr(vm, a0, c, sizeof(c));
        if (argc > 1) {
            if (js_to_bool(vm, a1)) { dom_class_add(vm->doc, bound, c); return jv_bool(1); }
            dom_class_remove(vm->doc, bound, c); return jv_bool(0);
        }
        return jv_bool(dom_class_toggle(vm->doc, bound, c));
    }
    case BI_CL_CONTAINS: {
        char c[64]; js_val_to_cstr(vm, a0, c, sizeof(c));
        return jv_bool(dom_class_has(vm->doc, bound, c));
    }
    case BI_ST_SET_PROP: {
        char p[64], v[128];
        js_val_to_cstr(vm, a0, p, sizeof(p));
        js_val_to_cstr(vm, a1, v, sizeof(v));
        dom_style_set_prop(vm->doc, bound, p, v);
        return jv_undef();
    }
    case BI_ST_GET_PROP: {
        char p[64], v[128];
        js_val_to_cstr(vm, a0, p, sizeof(p));
        dom_style_get_prop(vm->doc, bound, p, v, sizeof(v));
        return js_mk_cstr(vm, v);
    }

    /* Event object methods */
    case BI_EV_PREVENT:
        if (bound >= 0 && bound < vm->obj_count) js_obj_set_key(vm, bound, "defaultPrevented", jv_bool(1));
        return jv_undef();
    case BI_EV_STOP:
        if (bound >= 0 && bound < vm->obj_count) js_obj_set_key(vm, bound, "_stopped", jv_bool(1));
        return jv_undef();

    /* Location methods */
    case BI_LOC_RELOAD:
        if (vm->nav_fn && vm->doc) vm->nav_fn(vm->nav_ctx, vm->doc->base_url);
        return jv_undef();
    case BI_LOC_ASSIGN: {
        char ubuf[512]; js_val_to_cstr(vm, a0, ubuf, sizeof(ubuf));
        if (vm->nav_fn) vm->nav_fn(vm->nav_ctx, ubuf);
        return jv_undef();
    }

    /* URLSearchParams methods */
    case BI_USP_GET:
    case BI_USP_HAS:
    case BI_USP_SET:
    case BI_USP_APPEND:
    case BI_USP_DELETE:
    case BI_USP_STR: {
        int f1 = 0, f2 = 0;
        struct js_val kv = js_obj_get_key(vm, bound, "_keys", &f1);
        struct js_val vv = js_obj_get_key(vm, bound, "_vals", &f2);
        if (!f1 || !f2 || kv.type != JV_OBJ || vv.type != JV_OBJ) return jv_null();
        s32 karr = kv.u.idx, varr = vv.u.idx;
        s32 l = vm->objs[karr].arr_len;
        if (bid == BI_USP_STR) {
            char out[1024]; int pos = 0;
            for (s32 i = 0; i < l && pos + 8 < (int)sizeof(out); i++) {
                if (i > 0) out[pos++] = '&';
                char kb[128], vb[256], ek[256], ev[512];
                js_val_to_cstr(vm, js_arr_get_idx(vm, karr, i), kb, sizeof(kb));
                js_val_to_cstr(vm, js_arr_get_idx(vm, varr, i), vb, sizeof(vb));
                web_url_encode(kb, ek, sizeof(ek), 1);
                web_url_encode(vb, ev, sizeof(ev), 1);
                int kl = js_strlen(ek), vl = js_strlen(ev);
                if (pos + kl + vl + 2 >= (int)sizeof(out)) break;
                js_memcpy(out + pos, ek, (u32)kl); pos += kl;
                out[pos++] = '=';
                js_memcpy(out + pos, ev, (u32)vl); pos += vl;
            }
            return js_mk_str(vm, out, pos);
        }
        char qk[128]; js_val_to_cstr(vm, a0, qk, sizeof(qk));
        if (bid == BI_USP_APPEND) {
            char qv[256]; js_val_to_cstr(vm, a1, qv, sizeof(qv));
            js_arr_set_idx(vm, karr, l, js_mk_cstr(vm, qk));
            js_arr_set_idx(vm, varr, l, js_mk_cstr(vm, qv));
            return jv_undef();
        }
        for (s32 i = 0; i < l; i++) {
            const char *ek = js_get_str(vm, js_arr_get_idx(vm, karr, i).u.str_ref);
            if (js_strcmp(ek, qk) == 0) {
                if (bid == BI_USP_GET) return js_arr_get_idx(vm, varr, i);
                if (bid == BI_USP_HAS) return jv_bool(1);
                if (bid == BI_USP_SET) {
                    char qv[256]; js_val_to_cstr(vm, a1, qv, sizeof(qv));
                    js_arr_set_idx(vm, varr, i, js_mk_cstr(vm, qv));
                    s32 w = i + 1;
                    for (s32 r = i + 1; r < l; r++) {
                        if (js_strcmp(js_get_str(vm, js_arr_get_idx(vm, karr, r).u.str_ref), qk) != 0) {
                            js_arr_set_idx(vm, karr, w, js_arr_get_idx(vm, karr, r));
                            js_arr_set_idx(vm, varr, w, js_arr_get_idx(vm, varr, r));
                            w++;
                        }
                    }
                    vm->objs[karr].arr_len = w;
                    vm->objs[varr].arr_len = w;
                    return jv_undef();
                }
            }
        }
        if (bid == BI_USP_SET) {
            char qv[256]; js_val_to_cstr(vm, a1, qv, sizeof(qv));
            js_arr_set_idx(vm, karr, l, js_mk_cstr(vm, qk));
            js_arr_set_idx(vm, varr, l, js_mk_cstr(vm, qv));
            return jv_undef();
        }
        if (bid == BI_USP_DELETE) {
            s32 w = 0;
            for (s32 r = 0; r < l; r++) {
                if (js_strcmp(js_get_str(vm, js_arr_get_idx(vm, karr, r).u.str_ref), qk) != 0) {
                    js_arr_set_idx(vm, karr, w, js_arr_get_idx(vm, karr, r));
                    js_arr_set_idx(vm, varr, w, js_arr_get_idx(vm, varr, r));
                    w++;
                }
            }
            vm->objs[karr].arr_len = w;
            vm->objs[varr].arr_len = w;
            return jv_undef();
        }
        return (bid == BI_USP_HAS) ? jv_bool(0) : jv_null();
    }

    /* `fetch(url, opts)` & Promise-like `.then(cb)` / `.catch(cb)` */
    case BI_FETCH: {
        char raw_u[512], full_u[512];
        js_val_to_cstr(vm, a0, raw_u, sizeof(raw_u));
        if (!web_url_resolve(vm->doc ? vm->doc->base_url : "", raw_u, full_u, sizeof(full_u)))
            js_memcpy(full_u, raw_u, (u32)js_strlen(raw_u) + 1);

        char method[16] = "GET";
        char body_buf[1024]; body_buf[0] = 0;
        u32 body_len = 0;
        if (a1.type == JV_OBJ && a1.u.idx >= 0) {
            int f = 0;
            struct js_val mv = js_obj_get_key(vm, a1.u.idx, "method", &f);
            if (f) js_val_to_cstr(vm, mv, method, sizeof(method));
            struct js_val bv = js_obj_get_key(vm, a1.u.idx, "body", &f);
            if (f) body_len = (u32)js_val_to_cstr(vm, bv, body_buf, sizeof(body_buf));
        }

        struct web_request req;
        struct web_response resp;
        js_memset(&req, 0, sizeof(req));
        req.url = full_u;
        req.dest = "empty";
        req.method = method;
        req.body = body_len ? (const u8 *)body_buf : 0;
        req.body_len = body_len;
        req.max_bytes = 256 * 1024;
        req.check_cert = 1;
        int ok = web_fetch(&req, &resp);

        s32 robj = js_alloc_obj(vm, JOBJ_PLAIN);
        s32 pobj = js_alloc_obj(vm, JOBJ_PLAIN);
        if (robj < 0 || pobj < 0) return jv_undef();

        u32 body_cap = resp.len > 65536 ? 65536 : resp.len;
        struct js_val bstr = ok && resp.data ? js_mk_str(vm, (const char *)resp.data, (int)body_cap) : js_mk_cstr(vm, "");
        js_obj_set_key(vm, robj, "ok", jv_bool(ok && resp.status >= 200 && resp.status < 300));
        js_obj_set_key(vm, robj, "status", jv_int(resp.status));
        js_obj_set_key(vm, robj, "url", js_mk_cstr(vm, resp.final_url));
        js_obj_set_key(vm, robj, "_body", bstr);
        js_obj_set_key(vm, robj, "text", jv_builtin(BI_RESP_TEXT, (s16)robj));
        js_obj_set_key(vm, robj, "json", jv_builtin(BI_RESP_JSON, (s16)robj));

        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = robj;
        js_obj_set_key(vm, pobj, "_val", rv);
        js_obj_set_key(vm, pobj, "_err", jv_bool(!ok));
        js_obj_set_key(vm, pobj, "then", jv_builtin(BI_PROMISE_THEN, (s16)pobj));
        js_obj_set_key(vm, pobj, "catch", jv_builtin(BI_PROMISE_CATCH, (s16)pobj));
        struct js_val pv = {JV_OBJ, 0, 0, {0}}; pv.u.idx = pobj;
        return pv;
    }
    case BI_RESP_TEXT:
    case BI_RESP_JSON: {
        int f = 0;
        struct js_val bstr = js_obj_get_key(vm, bound, "_body", &f);
        struct js_val res = bstr;
        if (bid == BI_RESP_JSON) {
            const char *s = js_get_str(vm, bstr.u.str_ref);
            struct json_p jp = {vm, s, 0, js_strlen(s)};
            res = json_parse_val(&jp, 0);
        }
        s32 pobj = js_alloc_obj(vm, JOBJ_PLAIN);
        if (pobj < 0) return res;
        js_obj_set_key(vm, pobj, "_val", res);
        js_obj_set_key(vm, pobj, "_err", jv_bool(0));
        js_obj_set_key(vm, pobj, "then", jv_builtin(BI_PROMISE_THEN, (s16)pobj));
        js_obj_set_key(vm, pobj, "catch", jv_builtin(BI_PROMISE_CATCH, (s16)pobj));
        struct js_val pv = {JV_OBJ, 0, 0, {0}}; pv.u.idx = pobj;
        return pv;
    }
    case BI_PROMISE_THEN:
    case BI_PROMISE_CATCH: {
        int f = 0;
        struct js_val is_err = js_obj_get_key(vm, bound, "_err", &f);
        struct js_val cur_v = js_obj_get_key(vm, bound, "_val", &f);
        struct js_val next_v = cur_v;
        if (bid == BI_PROMISE_THEN && !js_to_bool(vm, is_err)) {
            next_v = js_call_fn(vm, a0, jv_undef(), 1, &cur_v);
            /* Auto-unwrap returned Promise `{ _val }` */
            if (next_v.type == JV_OBJ && next_v.u.idx >= 0) {
                int has_inner = 0;
                struct js_val inner = js_obj_get_key(vm, next_v.u.idx, "_val", &has_inner);
                if (has_inner) return next_v;
                (void)inner;
            }
        } else if (bid == BI_PROMISE_CATCH && js_to_bool(vm, is_err)) {
            next_v = js_call_fn(vm, a0, jv_undef(), 1, &cur_v);
        }
        s32 nobj = js_alloc_obj(vm, JOBJ_PLAIN);
        if (nobj < 0) return next_v;
        js_obj_set_key(vm, nobj, "_val", next_v);
        js_obj_set_key(vm, nobj, "_err", jv_bool(0));
        js_obj_set_key(vm, nobj, "then", jv_builtin(BI_PROMISE_THEN, (s16)nobj));
        js_obj_set_key(vm, nobj, "catch", jv_builtin(BI_PROMISE_CATCH, (s16)nobj));
        struct js_val pv = {JV_OBJ, 0, 0, {0}}; pv.u.idx = nobj;
        return pv;
    }

    /* XMLHttpRequest */
    case BI_XHR_OPEN: {
        char m[16], u[512];
        js_val_to_cstr(vm, a0, m, sizeof(m));
        js_val_to_cstr(vm, a1, u, sizeof(u));
        js_obj_set_key(vm, bound, "_method", js_mk_cstr(vm, m));
        js_obj_set_key(vm, bound, "_url", js_mk_cstr(vm, u));
        js_obj_set_key(vm, bound, "readyState", jv_int(1));
        return jv_undef();
    }
    case BI_XHR_HDR:
        return jv_undef();
    case BI_XHR_SEND: {
        int f = 0;
        char m[16] = "GET", raw_u[512] = "", full_u[512] = "", bbuf[1024] = "";
        js_val_to_cstr(vm, js_obj_get_key(vm, bound, "_method", &f), m, sizeof(m));
        js_val_to_cstr(vm, js_obj_get_key(vm, bound, "_url", &f), raw_u, sizeof(raw_u));
        if (!web_url_resolve(vm->doc ? vm->doc->base_url : "", raw_u, full_u, sizeof(full_u)))
            js_memcpy(full_u, raw_u, (u32)js_strlen(raw_u) + 1);
        u32 blen = (argc > 0 && a0.type != JV_NULL && a0.type != JV_UNDEF)
            ? (u32)js_val_to_cstr(vm, a0, bbuf, sizeof(bbuf)) : 0;

        struct web_request req; struct web_response resp;
        js_memset(&req, 0, sizeof(req));
        req.url = full_u; req.method = m; req.dest = "empty";
        req.body = blen ? (const u8 *)bbuf : 0; req.body_len = blen;
        req.max_bytes = 256 * 1024; req.check_cert = 1;
        int ok = web_fetch(&req, &resp);
        u32 cap = resp.len > 65536 ? 65536 : resp.len;
        struct js_val txt = (ok && resp.data) ? js_mk_str(vm, (const char *)resp.data, (int)cap) : js_mk_cstr(vm, "");
        js_obj_set_key(vm, bound, "readyState", jv_int(4));
        js_obj_set_key(vm, bound, "status", jv_int(resp.status));
        js_obj_set_key(vm, bound, "responseText", txt);
        js_obj_set_key(vm, bound, "response", txt);
        struct js_val xself = {JV_OBJ, 0, 0, {0}}; xself.u.idx = bound;
        struct js_val cb1 = js_obj_get_key(vm, bound, "onreadystatechange", &f);
        if (f) js_call_fn(vm, cb1, xself, 0, 0);
        struct js_val cb2 = js_obj_get_key(vm, bound, ok ? "onload" : "onerror", &f);
        if (f) js_call_fn(vm, cb2, xself, 0, 0);
        return jv_undef();
    }

    /* Canvas 2D Context Methods */
    case BI_C2D_FILL_RECT:
    case BI_C2D_CLEAR_RECT:
    case BI_C2D_STROKE_RECT: {
        struct web_canvas_slot *cv = css_canvas_get(vm->ls, bound);
        u16 *px = css_canvas_pixels(vm->ls, cv);
        if (!cv || !px) return jv_undef();
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        struct render_surface sf;
        surf_init(&sf, px, cv->w, cv->h);
        int rx = c2->tx + js_to_int32(vm, a0), ry = c2->ty + js_to_int32(vm, a1);
        int rw = js_to_int32(vm, a2), rh = argc > 3 ? js_to_int32(vm, argv[3]) : 0;
        if (bid == BI_C2D_CLEAR_RECT) surf_fill_rect(&sf, rx, ry, rw, rh, CSS_RGB(255, 255, 255));
        else if (bid == BI_C2D_FILL_RECT) surf_fill_rect(&sf, rx, ry, rw, rh, c2->fill_col);
        else surf_stroke_round_rect(&sf, rx, ry, rw, rh, 0, c2->line_width, c2->stroke_col);
        if (vm->doc) vm->doc->dirty_gen++;
        return jv_undef();
    }
    case BI_C2D_FILL_TEXT: {
        struct web_canvas_slot *cv = css_canvas_get(vm->ls, bound);
        u16 *px = css_canvas_pixels(vm->ls, cv);
        if (!cv || !px) return jv_undef();
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        struct render_surface sf;
        surf_init(&sf, px, cv->w, cv->h);
        char txt[256];
        int tl = js_val_to_cstr(vm, a0, txt, sizeof(txt));
        int tx = c2->tx + js_to_int32(vm, a1);
        int ty = c2->ty + js_to_int32(vm, a2) - (c2->font_px * 75 / 100); /* baseline -> top */
        font_draw_utf8(&sf, tx, ty, txt, tl, c2->font_px, c2->font_bold, 0, c2->font_mono, c2->fill_col);
        if (vm->doc) vm->doc->dirty_gen++;
        return jv_undef();
    }
    case BI_C2D_MEAS_TEXT: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        char txt[256]; int tl = js_val_to_cstr(vm, a0, txt, sizeof(txt));
        int w = font_measure_utf8(txt, tl, c2->font_px, c2->font_bold, c2->font_mono);
        s32 o = js_alloc_obj(vm, JOBJ_PLAIN);
        if (o >= 0) js_obj_set_key(vm, o, "width", jv_int(w));
        struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = o; return rv;
    }
    case BI_C2D_BEGIN:
        vm->ctx2d[bound].path_count = 0;
        return jv_undef();
    case BI_C2D_CLOSE: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        if (c2->path_count >= 2 && c2->path_count < JS_MAX_PATH_PTS) {
            c2->path[c2->path_count].x = c2->path[0].x;
            c2->path[c2->path_count].y = c2->path[0].y;
            c2->path[c2->path_count].move = 0;
            c2->path_count++;
        }
        return jv_undef();
    }
    case BI_C2D_MOVETO:
    case BI_C2D_LINETO: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        if (c2->path_count < JS_MAX_PATH_PTS) {
            c2->path[c2->path_count].x = (s16)(c2->tx + js_to_int32(vm, a0));
            c2->path[c2->path_count].y = (s16)(c2->ty + js_to_int32(vm, a1));
            c2->path[c2->path_count].move = (bid == BI_C2D_MOVETO) ? 1 : 0;
            c2->path_count++;
        }
        return jv_undef();
    }
    case BI_C2D_RECT: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        int rx = c2->tx + js_to_int32(vm, a0), ry = c2->ty + js_to_int32(vm, a1);
        int rw = js_to_int32(vm, a2), rh = argc > 3 ? js_to_int32(vm, argv[3]) : 0;
        if (c2->path_count + 5 <= JS_MAX_PATH_PTS) {
            c2->path[c2->path_count].x = (s16)rx;      c2->path[c2->path_count].y = (s16)ry;      c2->path[c2->path_count++].move = 1;
            c2->path[c2->path_count].x = (s16)(rx+rw); c2->path[c2->path_count].y = (s16)ry;      c2->path[c2->path_count++].move = 0;
            c2->path[c2->path_count].x = (s16)(rx+rw); c2->path[c2->path_count].y = (s16)(ry+rh); c2->path[c2->path_count++].move = 0;
            c2->path[c2->path_count].x = (s16)rx;      c2->path[c2->path_count].y = (s16)(ry+rh); c2->path[c2->path_count++].move = 0;
            c2->path[c2->path_count].x = (s16)rx;      c2->path[c2->path_count].y = (s16)ry;      c2->path[c2->path_count++].move = 0;
        }
        return jv_undef();
    }
    case BI_C2D_ARC: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        int cx = c2->tx + js_to_int32(vm, a0), cy = c2->ty + js_to_int32(vm, a1);
        int r  = js_to_int32(vm, a2);
        s64 a_start = argc > 3 ? js_to_num(vm, argv[3], 0) : 0;
        s64 a_end   = argc > 4 ? js_to_num(vm, argv[4], 0) : 62832LL;
        int steps = 24;
        for (int s = 0; s <= steps && c2->path_count < JS_MAX_PATH_PTS; s++) {
            s64 ang = a_start + s64_div((a_end - a_start) * s, steps);
            int px = cx + (int)s64_div((s64)r * fp_cos(ang), JS_SCALE);
            int py = cy + (int)s64_div((s64)r * fp_sin(ang), JS_SCALE);
            c2->path[c2->path_count].x = (s16)px;
            c2->path[c2->path_count].y = (s16)py;
            c2->path[c2->path_count].move = (s == 0) ? 1 : 0;
            c2->path_count++;
        }
        return jv_undef();
    }
    case BI_C2D_STROKE:
    case BI_C2D_FILL: {
        struct web_canvas_slot *cv = css_canvas_get(vm->ls, bound);
        u16 *px = css_canvas_pixels(vm->ls, cv);
        if (!cv || !px) return jv_undef();
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        struct render_surface sf;
        surf_init(&sf, px, cv->w, cv->h);
        if (bid == BI_C2D_STROKE) {
            for (int i = 1; i < c2->path_count; i++) {
                if (!c2->path[i].move)
                    surf_draw_line(&sf, c2->path[i - 1].x, c2->path[i - 1].y,
                                   c2->path[i].x, c2->path[i].y, c2->line_width, c2->stroke_col);
            }
        } else if (c2->path_count >= 3) {
            /* Scanline polygon fill across path bounding box */
            int min_y = cv->h, max_y = 0;
            for (int i = 0; i < c2->path_count; i++) {
                if (c2->path[i].y < min_y) min_y = c2->path[i].y;
                if (c2->path[i].y > max_y) max_y = c2->path[i].y;
            }
            if (min_y < 0) min_y = 0;
            if (max_y >= cv->h) max_y = cv->h - 1;
            for (int sy = min_y; sy <= max_y; sy++) {
                int xs[32], xc = 0;
                int sub_start = 0;
                for (int i = 1; i <= c2->path_count && xc < 32; i++) {
                    int p1 = i - 1;
                    int p2 = (i < c2->path_count && !c2->path[i].move) ? i : sub_start;
                    if (i < c2->path_count && c2->path[i].move) sub_start = i;
                    int y1 = c2->path[p1].y, y2 = c2->path[p2].y;
                    if ((y1 <= sy && y2 > sy) || (y2 <= sy && y1 > sy)) {
                        int x1 = c2->path[p1].x, x2 = c2->path[p2].x;
                        xs[xc++] = x1 + ((sy - y1) * (x2 - x1)) / (y2 - y1);
                    }
                }
                for (int a = 1; a < xc; a++) {
                    int k = xs[a], b = a - 1;
                    while (b >= 0 && xs[b] > k) { xs[b + 1] = xs[b]; b--; }
                    xs[b + 1] = k;
                }
                for (int a = 0; a + 1 < xc; a += 2) {
                    surf_fill_rect(&sf, xs[a], sy, xs[a + 1] - xs[a] + 1, 1, c2->fill_col);
                }
            }
        }
        if (vm->doc) vm->doc->dirty_gen++;
        return jv_undef();
    }
    case BI_C2D_SAVE: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        c2->saved_fill = c2->fill_col; c2->saved_stroke = c2->stroke_col;
        c2->saved_tx = c2->tx; c2->saved_ty = c2->ty;
        return jv_undef();
    }
    case BI_C2D_RESTORE: {
        struct js_canvas_ctx2d *c2 = &vm->ctx2d[bound];
        c2->fill_col = c2->saved_fill; c2->stroke_col = c2->saved_stroke;
        c2->tx = c2->saved_tx; c2->ty = c2->saved_ty;
        return jv_undef();
    }
    case BI_C2D_TRANSLATE:
        vm->ctx2d[bound].tx = (s16)(vm->ctx2d[bound].tx + js_to_int32(vm, a0));
        vm->ctx2d[bound].ty = (s16)(vm->ctx2d[bound].ty + js_to_int32(vm, a1));
        return jv_undef();

    default:
        return jv_undef();
    }
}

/* ---- Function Call & AST Evaluator ---- */

static int check_budget(struct js_vm *vm)
{
    if (vm->step_budget <= 0) return 0;
    vm->step_budget--;
    if ((vm->step_budget & 4095) == 0 && vm->poll_fn) {
        if (vm->poll_fn()) { vm->step_budget = 0; return 0; }
    }
    return 1;
}

static void bind_destructured(struct js_vm *vm, struct exec_ctx *ctx, s32 env,
                              u8 pat_flags, s16 pat_head, struct js_val iv, int is_var, int is_const)
{
    if (pat_flags & 4) {
        int is_arr = (iv.type == JV_OBJ && iv.u.idx >= 0 && vm->objs[iv.u.idx].kind == JOBJ_ARRAY);
        s32 alen = is_arr ? vm->objs[iv.u.idx].arr_len : 0;
        s32 idx = 0;
        for (s16 p = pat_head; p >= 0; p = vm->ast[p].b, idx++) {
            if (!vm->ast[p].str_ref) continue;
            if (vm->ast[p].op == 1) {
                s32 rarr = js_alloc_obj(vm, JOBJ_ARRAY);
                if (rarr >= 0 && is_arr) {
                    for (s32 ri = idx, oi = 0; ri < alen; ri++, oi++)
                        js_arr_set_idx(vm, rarr, oi, js_arr_get_idx(vm, iv.u.idx, ri));
                }
                struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = rarr;
                js_env_define(vm, env, vm->ast[p].str_ref, rv, is_var, is_const);
                break;
            }
            struct js_val ev = (is_arr && idx < alen) ? js_arr_get_idx(vm, iv.u.idx, idx) : jv_undef();
            if (ev.type == JV_UNDEF && vm->ast[p].a >= 0) ev = eval_node(vm, ctx, vm->ast[p].a);
            js_env_define(vm, env, vm->ast[p].str_ref, ev, is_var, is_const);
        }
    } else if (pat_flags & 8) {
        for (s16 pr = pat_head; pr >= 0; pr = vm->ast[pr].c) {
            struct js_val pv = (iv.type != JV_UNDEF && iv.type != JV_NULL)
                ? js_prop_get_ref(vm, iv, vm->ast[pr].str_ref) : jv_undef();
            if (pv.type == JV_UNDEF && vm->ast[pr].a >= 0) pv = eval_node(vm, ctx, vm->ast[pr].a);
            js_env_define(vm, env, (u32)vm->ast[pr].num_hi, pv, is_var, is_const);
        }
    }
}

static struct js_val js_call_fn(struct js_vm *vm, struct js_val fn, struct js_val this_val,
                                int argc, const struct js_val *argv)
{
    if (!check_budget(vm)) return jv_undef();
    if (fn.type == JV_BUILTIN) {
        return js_exec_builtin(vm, fn.aux, fn.bound_id, this_val, argc, argv);
    }
    if (fn.type == JV_OBJ && fn.u.idx >= 0 && fn.u.idx < vm->obj_count &&
        vm->objs[fn.u.idx].kind == JOBJ_FUNC) {
        s16 fn_ast = (s16)vm->objs[fn.u.idx].arr_len;
        s32 cap_env = vm->objs[fn.u.idx].env_idx;
        if (fn_ast < 0 || (u32)fn_ast >= vm->ast_count) return jv_undef();
        s32 saved_envs = vm->env_count;
        s32 saved_props = vm->prop_count;
        u32 saved_fgen = vm->func_gen;
        u32 saved_opgen = vm->obj_prop_gen;
        s32 call_env = js_alloc_env(vm, cap_env >= 0 ? cap_env : vm->global_env, 1);

        /* Bind formal parameters (including rest & destructuring patterns) */
        int ai = 0;
        for (s16 p = vm->ast[fn_ast].a; p >= 0; p = vm->ast[p].b, ai++) {
            if (vm->ast[p].op == 1) {
                s32 rarr = js_alloc_obj(vm, JOBJ_ARRAY);
                if (rarr >= 0) {
                    for (int ri = ai, oi = 0; ri < argc; ri++, oi++)
                        js_arr_set_idx(vm, rarr, oi, argv[ri]);
                }
                struct js_val rv = {JV_OBJ, 0, 0, {0}}; rv.u.idx = rarr;
                js_env_define(vm, call_env, vm->ast[p].str_ref, rv, 1, 0);
                break;
            }
            struct js_val pv = (ai < argc) ? argv[ai] : jv_undef();
            if (pv.type == JV_UNDEF && vm->ast[p].a >= 0) {
                struct exec_ctx dctx = {call_env, this_val, FLOW_NONE, jv_undef(), 0};
                pv = eval_node(vm, &dctx, vm->ast[p].a);
            }
            if (vm->ast[p].op & 12) {
                struct exec_ctx dctx = {call_env, this_val, FLOW_NONE, jv_undef(), 0};
                bind_destructured(vm, &dctx, call_env, vm->ast[p].op, vm->ast[p].c, pv, 1, 0);
            } else {
                js_env_define(vm, call_env, vm->ast[p].str_ref, pv, 1, 0);
            }
        }

        struct exec_ctx fctx = {call_env, this_val, FLOW_NONE, jv_undef(), 0};
        exec_node(vm, &fctx, vm->ast[fn_ast].b);
        struct js_val ret_v = (fctx.flow == FLOW_RETURN) ? fctx.flow_val : jv_undef();
        if (vm->func_gen == saved_fgen) {
            vm->env_count = saved_envs;
            if (vm->obj_prop_gen == saved_opgen)
                vm->prop_count = saved_props;
        }
        return ret_v;
    }
    return jv_undef();
}

/* Template string `${expr}` interpolation */
static struct js_val eval_template_str(struct js_vm *vm, struct exec_ctx *ctx, const char *raw)
{
    char out[2048];
    int o = 0, i = 0, len = js_strlen(raw);
    while (i < len && o + 1 < (int)sizeof(out)) {
        if (raw[i] == '$' && i + 1 < len && raw[i + 1] == '{') {
            i += 2;
            int es = i, depth = 1;
            while (i < len && depth > 0) {
                if (raw[i] == '{') depth++;
                else if (raw[i] == '}') { depth--; if (depth == 0) break; }
                i++;
            }
            int elen = i - es;
            if (i < len && raw[i] == '}') i++;
            if (elen > 0) {
                u32 tend = 0;
                u32 tstart = js_tokenize(vm, raw + es, (u32)elen, &tend);
                struct js_parser p = {vm, tstart, tend, 0};
                s16 ex = parse_expr(&p);
                if (!p.err && ex >= 0) {
                    struct js_val v = eval_node(vm, ctx, ex);
                    o += js_val_to_cstr(vm, v, out + o, (int)sizeof(out) - o);
                }
            }
        } else {
            out[o++] = raw[i++];
        }
    }
    return js_mk_str(vm, out, o);
}

static struct js_val apply_bin_op(struct js_vm *vm, u8 op, struct js_val lv, struct js_val rv)
{
    if (op == TOK_PLUS) {
        if (lv.type == JV_STR || rv.type == JV_STR || lv.type == JV_OBJ || rv.type == JV_OBJ) {
            char b1[1024], b2[1024];
            int l1 = js_val_to_cstr(vm, lv, b1, sizeof(b1));
            int l2 = js_val_to_cstr(vm, rv, b2, sizeof(b2));
            char comb[2048];
            if (l1 > 1020) l1 = 1020;
            if (l2 > 1020) l2 = 1020;
            js_memcpy(comb, b1, (u32)l1);
            js_memcpy(comb + l1, b2, (u32)l2);
            return js_mk_str(vm, comb, l1 + l2);
        }
    }
    if (op == TOK_EQ)   return jv_bool(js_loose_eq(vm, lv, rv));
    if (op == TOK_NEQ)  return jv_bool(!js_loose_eq(vm, lv, rv));
    if (op == TOK_SEQ)  return jv_bool(js_strict_eq(vm, lv, rv));
    if (op == TOK_SNEQ) return jv_bool(!js_strict_eq(vm, lv, rv));

    if (op == TOK_LT || op == TOK_LTE || op == TOK_GT || op == TOK_GTE) {
        if (lv.type == JV_STR && rv.type == JV_STR) {
            int cmp = js_strcmp(js_get_str(vm, lv.u.str_ref), js_get_str(vm, rv.u.str_ref));
            if (op == TOK_LT)  return jv_bool(cmp < 0);
            if (op == TOK_LTE) return jv_bool(cmp <= 0);
            if (op == TOK_GT)  return jv_bool(cmp > 0);
            return jv_bool(cmp >= 0);
        }
        int nl = 0, nr = 0;
        s64 a = js_to_num(vm, lv, &nl), b = js_to_num(vm, rv, &nr);
        if (nl || nr) return jv_bool(0);
        if (op == TOK_LT)  return jv_bool(a < b);
        if (op == TOK_LTE) return jv_bool(a <= b);
        if (op == TOK_GT)  return jv_bool(a > b);
        return jv_bool(a >= b);
    }

    if (op == TOK_IN) {
        char k[96]; js_val_to_cstr(vm, lv, k, sizeof(k));
        if (rv.type == JV_OBJ && rv.u.idx >= 0) {
            int f = 0; js_obj_get_key(vm, rv.u.idx, k, &f);
            return jv_bool(f);
        }
        return jv_bool(js_prop_get(vm, rv, k).type != JV_UNDEF);
    }
    if (op == TOK_INSTANCEOF) return jv_bool(lv.type == JV_OBJ || lv.type == JV_DOM_NODE);

    int nl = 0, nr = 0;
    s64 a = js_to_num(vm, lv, &nl), b = js_to_num(vm, rv, &nr);
    if (op == TOK_BIT_AND || op == TOK_BIT_OR || op == TOK_BIT_XOR ||
        op == TOK_SHL || op == TOK_SHR || op == TOK_USHR) {
        s32 ia = nl ? 0 : (s32)s64_div(a, JS_SCALE);
        s32 ib = nr ? 0 : (s32)s64_div(b, JS_SCALE);
        if (op == TOK_BIT_AND) return jv_int(ia & ib);
        if (op == TOK_BIT_OR)  return jv_int(ia | ib);
        if (op == TOK_BIT_XOR) return jv_int(ia ^ ib);
        if (op == TOK_SHL)     return jv_int(ia << (ib & 31));
        if (op == TOK_SHR)     return jv_int(ia >> (ib & 31));
        return jv_num((s64)((u32)ia >> (ib & 31)) * JS_SCALE);
    }

    if (nl || nr) return jv_nan();
    switch (op) {
    case TOK_PLUS:    return jv_num(a + b);
    case TOK_MINUS:   return jv_num(a - b);
    case TOK_STAR:    return jv_num(fp_mul(a, b));
    case TOK_SLASH:   return b == 0 ? jv_nan() : jv_num(fp_div(a, b));
    case TOK_PERCENT: return b == 0 ? jv_nan() : jv_num(s64_mod(a, b));
    case TOK_POW: {
        int exp = (int)s64_div(b, JS_SCALE);
        s64 acc = JS_SCALE;
        for (int i = 0; i < (exp < 0 ? -exp : exp) && i < 30; i++) acc = fp_mul(acc, a);
        return jv_num(exp < 0 ? fp_div(JS_SCALE, acc) : acc);
    }
    default: return jv_undef();
    }
}

static struct js_val eval_node(struct js_vm *vm, struct exec_ctx *ctx, s16 node_idx)
{
    if (node_idx < 0 || (u32)node_idx >= vm->ast_count || ctx->flow || !check_budget(vm) ||
        ctx->depth > 40 || vm->total_depth > 48)
        return jv_undef();

    ctx->depth++;
    vm->total_depth++;
    const struct js_ast *n = &vm->ast[node_idx];
    struct js_val res = jv_undef();

    switch (n->kind) {
    case AST_LITERAL:
        if (n->op == 0) res = jv_undef();
        else if (n->op == 1) res = jv_null();
        else if (n->op == 2) res = jv_bool(0);
        else if (n->op == 3) res = jv_bool(1);
        else if (n->op == 4) {
            u64 bits = ((u64)(u32)n->num_hi << 32) | (u64)n->str_ref;
            res = jv_num((s64)bits);
        } else if (n->op == 5) {
            res.type = JV_STR; res.u.str_ref = n->str_ref;
        } else if (n->op == 6) {
            res = eval_template_str(vm, ctx, js_get_str(vm, n->str_ref));
        }
        break;

    case AST_THIS:
        res = ctx->this_val;
        break;

    case AST_IDENT: {
        if (!js_env_get_ref(vm, ctx->env, n->str_ref, &res)) {
            /* Fallback: HTML elements with `id` exposed on window (classic DOM rule!) */
            if (vm->doc) {
                const char *name = js_get_str(vm, n->str_ref);
                int by_id = dom_get_element_by_id(vm->doc, name);
                if (by_id > 0) res = jv_dom(by_id);
            }
        }
        break;
    }

    case AST_FUNC: {
        vm->func_gen++;
        s32 fobj = js_alloc_obj(vm, JOBJ_FUNC);
        if (fobj >= 0) {
            vm->objs[fobj].arr_len = node_idx;
            vm->objs[fobj].env_idx = ctx->env;
            res.type = JV_OBJ;
            res.u.idx = fobj;
            if (n->str_ref) js_env_define(vm, ctx->env, n->str_ref, res, 1, 0);
        }
        break;
    }

    case AST_ARRAY: {
        s32 aobj = js_alloc_obj(vm, JOBJ_ARRAY);
        if (aobj >= 0) {
            s32 ai = 0;
            for (s16 it = n->a; it >= 0; it = vm->ast[it].b) {
                struct js_val iv = eval_node(vm, ctx, vm->ast[it].a);
                if (vm->ast[it].op && iv.type == JV_OBJ && iv.u.idx >= 0 && vm->objs[iv.u.idx].kind == JOBJ_ARRAY) {
                    s32 sl = vm->objs[iv.u.idx].arr_len;
                    for (s32 k = 0; k < sl; k++) js_arr_set_idx(vm, aobj, ai++, js_arr_get_idx(vm, iv.u.idx, k));
                } else {
                    js_arr_set_idx(vm, aobj, ai++, iv);
                }
            }
            res.type = JV_OBJ; res.u.idx = aobj;
        }
        break;
    }

    case AST_OBJECT: {
        s32 oobj = js_alloc_obj(vm, JOBJ_PLAIN);
        if (oobj >= 0) {
            for (s16 pr = n->a; pr >= 0; pr = vm->ast[pr].c) {
                if (vm->ast[pr].op == 2) {
                    struct js_val sv = eval_node(vm, ctx, vm->ast[pr].b);
                    if (sv.type == JV_OBJ && sv.u.idx >= 0 && sv.u.idx < vm->obj_count) {
                        for (s32 sp = vm->objs[sv.u.idx].first_prop; sp >= 0; sp = vm->props[sp].next_prop) {
                            if ((vm->props[sp].key_ref & 0xC0000000u) != 0xC0000000u)
                                js_obj_set_ref(vm, oobj, vm->props[sp].key_ref, vm->props[sp].val);
                        }
                    }
                    continue;
                }
                if (vm->ast[pr].op == 1) {
                    char kbuf[128];
                    struct js_val kv = eval_node(vm, ctx, vm->ast[pr].a);
                    js_val_to_cstr(vm, kv, kbuf, sizeof(kbuf));
                    struct js_val vv = eval_node(vm, ctx, vm->ast[pr].b);
                    js_obj_set_key(vm, oobj, kbuf, vv);
                } else {
                    struct js_val vv = eval_node(vm, ctx, vm->ast[pr].b);
                    js_obj_set_ref(vm, oobj, vm->ast[pr].str_ref, vv);
                }
            }
            res.type = JV_OBJ; res.u.idx = oobj;
        }
        break;
    }

    case AST_MEMBER: {
        struct js_val obj = eval_node(vm, ctx, n->a);
        if (n->op && (obj.type == JV_UNDEF || obj.type == JV_NULL)) { res = jv_undef(); break; }
        res = js_prop_get_ref(vm, obj, n->str_ref);
        break;
    }

    case AST_INDEX: {
        struct js_val obj = eval_node(vm, ctx, n->a);
        if (n->op && (obj.type == JV_UNDEF || obj.type == JV_NULL)) { res = jv_undef(); break; }
        struct js_val kv = eval_node(vm, ctx, n->b);
        if (obj.type == JV_OBJ && obj.u.idx >= 0 && vm->objs[obj.u.idx].kind == JOBJ_ARRAY && kv.type == JV_NUM) {
            res = js_arr_get_idx(vm, obj.u.idx, (s32)s64_div(kv.u.num, JS_SCALE));
        } else {
            char kbuf[128];
            js_val_to_cstr(vm, kv, kbuf, sizeof(kbuf));
            res = js_prop_get(vm, obj, kbuf);
        }
        break;
    }

    case AST_CALL: {
        struct js_val recv = jv_dom(-2);
        struct js_val fn = jv_undef();
        if (n->a >= 0 && vm->ast[n->a].kind == AST_MEMBER) {
            recv = eval_node(vm, ctx, vm->ast[n->a].a);
            if ((vm->ast[n->a].op || n->op == 2) && (recv.type == JV_UNDEF || recv.type == JV_NULL)) break;
            fn = js_prop_get_ref(vm, recv, vm->ast[n->a].str_ref);
        } else if (n->a >= 0 && vm->ast[n->a].kind == AST_INDEX) {
            recv = eval_node(vm, ctx, vm->ast[n->a].a);
            struct js_val kv = eval_node(vm, ctx, vm->ast[n->a].b);
            char kbuf[128]; js_val_to_cstr(vm, kv, kbuf, sizeof(kbuf));
            fn = js_prop_get(vm, recv, kbuf);
        } else {
            fn = eval_node(vm, ctx, n->a);
        }
        if (n->op == 2 && (fn.type == JV_UNDEF || fn.type == JV_NULL)) break;

        struct js_val argv[24];
        int argc = 0;
        for (s16 ag = n->b; ag >= 0 && argc < 24; ag = vm->ast[ag].b) {
            struct js_val av = eval_node(vm, ctx, vm->ast[ag].a);
            if (vm->ast[ag].op && av.type == JV_OBJ && av.u.idx >= 0 && vm->objs[av.u.idx].kind == JOBJ_ARRAY) {
                s32 sl = vm->objs[av.u.idx].arr_len;
                for (s32 k = 0; k < sl && argc < 24; k++) argv[argc++] = js_arr_get_idx(vm, av.u.idx, k);
            } else {
                argv[argc++] = av;
            }
        }

        /* `new Constructor(...)` */
        if (n->op == 1) {
            if (n->a >= 0 && vm->ast[n->a].kind == AST_IDENT) {
                const char *cname = js_get_str(vm, vm->ast[n->a].str_ref);
                if (js_strcmp(cname, "XMLHttpRequest") == 0) {
                    s32 x = js_alloc_obj(vm, JOBJ_XHR);
                    if (x >= 0) {
                        js_obj_set_key(vm, x, "open", jv_builtin(BI_XHR_OPEN, (s16)x));
                        js_obj_set_key(vm, x, "send", jv_builtin(BI_XHR_SEND, (s16)x));
                        js_obj_set_key(vm, x, "setRequestHeader", jv_builtin(BI_XHR_HDR, (s16)x));
                        js_obj_set_key(vm, x, "readyState", jv_int(0));
                        js_obj_set_key(vm, x, "status", jv_int(0));
                        res.type = JV_OBJ; res.u.idx = x;
                        break;
                    }
                }
                if (js_strcmp(cname, "Array") == 0) {
                    s32 a = js_alloc_obj(vm, JOBJ_ARRAY);
                    if (a >= 0) {
                        if (argc == 1 && argv[0].type == JV_NUM) vm->objs[a].arr_len = js_to_int32(vm, argv[0]);
                        else for (int i = 0; i < argc; i++) js_arr_set_idx(vm, a, i, argv[i]);
                        res.type = JV_OBJ; res.u.idx = a;
                        break;
                    }
                }
                if (js_strcmp(cname, "Date") == 0) {
                    s32 d = js_alloc_obj(vm, JOBJ_PLAIN);
                    if (d >= 0) {
                        struct js_val nowv = js_exec_builtin(vm, BI_DATE_NOW, 0, jv_undef(), 0, 0);
                        js_obj_set_key(vm, d, "getTime", jv_builtin(BI_DATE_NOW, 0));
                        js_obj_set_key(vm, d, "_ms", nowv);
                        res.type = JV_OBJ; res.u.idx = d;
                        break;
                    }
                }
                if (js_strcmp(cname, "URLSearchParams") == 0) {
                    s32 u = js_alloc_obj(vm, JOBJ_PLAIN);
                    s32 ka = js_alloc_obj(vm, JOBJ_ARRAY);
                    s32 va = js_alloc_obj(vm, JOBJ_ARRAY);
                    if (u >= 0 && ka >= 0 && va >= 0) {
                        if (argc > 0 && argv[0].type != JV_UNDEF && argv[0].type != JV_NULL) {
                            if (argv[0].type == JV_OBJ && argv[0].u.idx >= 0) {
                                for (s32 p = vm->objs[argv[0].u.idx].first_prop; p >= 0; p = vm->props[p].next_prop) {
                                    if ((vm->props[p].key_ref & 0xC0000000u) == 0xC0000000u) continue;
                                    char vb[256]; js_val_to_cstr(vm, vm->props[p].val, vb, sizeof(vb));
                                    s32 ix = vm->objs[ka].arr_len;
                                    js_arr_set_idx(vm, ka, ix, js_mk_cstr(vm, js_get_str(vm, vm->props[p].key_ref)));
                                    js_arr_set_idx(vm, va, ix, js_mk_cstr(vm, vb));
                                }
                            } else {
                                char qs[512]; js_val_to_cstr(vm, argv[0], qs, sizeof(qs));
                                usp_parse_query(vm, ka, va, qs);
                            }
                        }
                        struct js_val kv = {JV_OBJ, 0, 0, {0}}; kv.u.idx = ka;
                        struct js_val vv = {JV_OBJ, 0, 0, {0}}; vv.u.idx = va;
                        js_obj_set_key(vm, u, "_keys", kv);
                        js_obj_set_key(vm, u, "_vals", vv);
                        js_obj_set_key(vm, u, "get", jv_builtin(BI_USP_GET, (s16)u));
                        js_obj_set_key(vm, u, "has", jv_builtin(BI_USP_HAS, (s16)u));
                        js_obj_set_key(vm, u, "set", jv_builtin(BI_USP_SET, (s16)u));
                        js_obj_set_key(vm, u, "append", jv_builtin(BI_USP_APPEND, (s16)u));
                        js_obj_set_key(vm, u, "delete", jv_builtin(BI_USP_DELETE, (s16)u));
                        js_obj_set_key(vm, u, "toString", jv_builtin(BI_USP_STR, (s16)u));
                        res.type = JV_OBJ; res.u.idx = u;
                        break;
                    }
                }
            }
            s32 inst = js_alloc_obj(vm, JOBJ_PLAIN);
            if (inst >= 0) {
                struct js_val this_obj = {JV_OBJ, 0, 0, {0}}; this_obj.u.idx = inst;
                struct js_val cr = js_call_fn(vm, fn, this_obj, argc, argv);
                res = (cr.type == JV_OBJ) ? cr : this_obj;
                break;
            }
        }

        res = js_call_fn(vm, fn, recv, argc, argv);
        break;
    }

    case AST_UNARY: {
        if (n->op == TOK_TYPEOF) {
            struct js_val v = jv_undef();
            if (n->a >= 0 && vm->ast[n->a].kind == AST_IDENT) {
                js_env_get_ref(vm, ctx->env, vm->ast[n->a].str_ref, &v);
            } else {
                v = eval_node(vm, ctx, n->a);
            }
            const char *ts = "object";
            if (v.type == JV_UNDEF) ts = "undefined";
            else if (v.type == JV_BOOL) ts = "boolean";
            else if (v.type == JV_NUM || v.type == JV_NAN) ts = "number";
            else if (v.type == JV_STR) ts = "string";
            else if (v.type == JV_BUILTIN || (v.type == JV_OBJ && v.u.idx >= 0 && vm->objs[v.u.idx].kind == JOBJ_FUNC))
                ts = "function";
            res = js_mk_cstr(vm, ts);
            break;
        }
        if (n->op == TOK_INC || n->op == TOK_DEC) {
            s64 delta = (n->op == TOK_INC) ? JS_SCALE : -JS_SCALE;
            struct js_val old_v = eval_node(vm, ctx, n->a);
            s64 old_n = js_to_num(vm, old_v, 0);
            struct js_val new_v = jv_num(old_n + delta);
            if (n->a >= 0 && vm->ast[n->a].kind == AST_IDENT) {
                js_env_set(vm, ctx->env, vm->ast[n->a].str_ref, new_v);
            } else if (n->a >= 0 && vm->ast[n->a].kind == AST_MEMBER) {
                struct js_val ob = eval_node(vm, ctx, vm->ast[n->a].a);
                js_prop_set_ref(vm, ob, vm->ast[n->a].str_ref, new_v);
            } else if (n->a >= 0 && vm->ast[n->a].kind == AST_INDEX) {
                struct js_val ob = eval_node(vm, ctx, vm->ast[n->a].a);
                struct js_val kv = eval_node(vm, ctx, vm->ast[n->a].b);
                char kb[64]; js_val_to_cstr(vm, kv, kb, sizeof(kb));
                js_prop_set(vm, ob, kb, new_v);
            }
            res = n->b ? jv_num(old_n) : new_v;
            break;
        }
        struct js_val v = eval_node(vm, ctx, n->a);
        if (n->op == TOK_NOT) res = jv_bool(!js_to_bool(vm, v));
        else if (n->op == TOK_MINUS) { int nan = 0; s64 m = js_to_num(vm, v, &nan); res = nan ? jv_nan() : jv_num(-m); }
        else if (n->op == TOK_PLUS)  { int nan = 0; s64 m = js_to_num(vm, v, &nan); res = nan ? jv_nan() : jv_num(m); }
        else if (n->op == TOK_BIT_NOT) res = jv_int(~js_to_int32(vm, v));
        else if (n->op == TOK_VOID) res = jv_undef();
        else if (n->op == TOK_DELETE) res = jv_bool(1);
        break;
    }

    case AST_BINARY: {
        if (n->op == TOK_COMMA) { eval_node(vm, ctx, n->a); res = eval_node(vm, ctx, n->b); break; }
        struct js_val lv = eval_node(vm, ctx, n->a);
        if (n->op == TOK_AND)     { res = js_to_bool(vm, lv) ? eval_node(vm, ctx, n->b) : lv; break; }
        if (n->op == TOK_OR)      { res = js_to_bool(vm, lv) ? lv : eval_node(vm, ctx, n->b); break; }
        if (n->op == TOK_NULLISH) { res = (lv.type == JV_UNDEF || lv.type == JV_NULL) ? eval_node(vm, ctx, n->b) : lv; break; }
        struct js_val rv = eval_node(vm, ctx, n->b);
        res = apply_bin_op(vm, n->op, lv, rv);
        break;
    }

    case AST_TERNARY: {
        struct js_val c = eval_node(vm, ctx, n->a);
        res = eval_node(vm, ctx, js_to_bool(vm, c) ? n->b : n->c);
        break;
    }

    case AST_ASSIGN_OP: {
        s16 lhs = n->a;
        if (lhs < 0) break;
        struct js_val new_val = jv_undef();
        u8 base_op = 0;
        if (n->op == TOK_ADD_ASSIGN) base_op = TOK_PLUS;
        else if (n->op == TOK_SUB_ASSIGN) base_op = TOK_MINUS;
        else if (n->op == TOK_MUL_ASSIGN) base_op = TOK_STAR;
        else if (n->op == TOK_DIV_ASSIGN) base_op = TOK_SLASH;
        else if (n->op == TOK_MOD_ASSIGN) base_op = TOK_PERCENT;

        if (vm->ast[lhs].kind == AST_IDENT) {
            if (n->op == TOK_ASSIGN) {
                new_val = eval_node(vm, ctx, n->b);
            } else {
                struct js_val cur = eval_node(vm, ctx, lhs);
                if (n->op == TOK_OR_ASSIGN && js_to_bool(vm, cur)) { res = cur; break; }
                if (n->op == TOK_AND_ASSIGN && !js_to_bool(vm, cur)) { res = cur; break; }
                if (n->op == TOK_NULLISH_ASSIGN && cur.type != JV_UNDEF && cur.type != JV_NULL) { res = cur; break; }
                struct js_val rv = eval_node(vm, ctx, n->b);
                new_val = base_op ? apply_bin_op(vm, base_op, cur, rv) : rv;
            }
            js_env_set(vm, ctx->env, vm->ast[lhs].str_ref, new_val);
            res = new_val;
        } else if (vm->ast[lhs].kind == AST_MEMBER) {
            struct js_val ob = eval_node(vm, ctx, vm->ast[lhs].a);
            u32 pref = vm->ast[lhs].str_ref;
            if (n->op == TOK_ASSIGN) new_val = eval_node(vm, ctx, n->b);
            else {
                struct js_val cur = js_prop_get_ref(vm, ob, pref);
                struct js_val rv = eval_node(vm, ctx, n->b);
                new_val = base_op ? apply_bin_op(vm, base_op, cur, rv) : rv;
            }
            js_prop_set_ref(vm, ob, pref, new_val);
            res = new_val;
        } else if (vm->ast[lhs].kind == AST_INDEX) {
            struct js_val ob = eval_node(vm, ctx, vm->ast[lhs].a);
            struct js_val kv = eval_node(vm, ctx, vm->ast[lhs].b);
            if (n->op == TOK_ASSIGN && ob.type == JV_OBJ && ob.u.idx >= 0 &&
                vm->objs[ob.u.idx].kind == JOBJ_ARRAY && kv.type == JV_NUM) {
                new_val = eval_node(vm, ctx, n->b);
                js_arr_set_idx(vm, ob.u.idx, (s32)s64_div(kv.u.num, JS_SCALE), new_val);
                res = new_val;
                break;
            }
            char kb[128]; js_val_to_cstr(vm, kv, kb, sizeof(kb));
            if (n->op == TOK_ASSIGN) new_val = eval_node(vm, ctx, n->b);
            else {
                struct js_val cur = js_prop_get(vm, ob, kb);
                struct js_val rv = eval_node(vm, ctx, n->b);
                new_val = base_op ? apply_bin_op(vm, base_op, cur, rv) : rv;
            }
            js_prop_set(vm, ob, kb, new_val);
            res = new_val;
        }
        break;
    }

    default:
        break;
    }

    ctx->depth--;
    vm->total_depth--;
    return res;
}

static void exec_node(struct js_vm *vm, struct exec_ctx *ctx, s16 node_idx)
{
    if (node_idx < 0 || (u32)node_idx >= vm->ast_count || ctx->flow || !check_budget(vm) ||
        ctx->depth > 40 || vm->total_depth > 48)
        return;

    ctx->depth++;
    vm->total_depth++;
    const struct js_ast *n = &vm->ast[node_idx];

    switch (n->kind) {
    case AST_NOP:
        break;
    case AST_PROGRAM:
    case AST_BLOCK: {
        s32 prev_env = ctx->env;
        s32 saved_envs = vm->env_count;
        u32 saved_fgen = vm->func_gen;
        int alloc_scope = (n->kind == AST_BLOCK && (n->op & 1));
        if (alloc_scope) ctx->env = js_alloc_env(vm, prev_env, 0);
        /* Hoist `function name() {}` declarations inside block/program first */
        if (n->kind == AST_PROGRAM || (n->op & 2)) {
            for (s16 lnk = n->a; lnk >= 0; lnk = vm->ast[lnk].b) {
                s16 st = vm->ast[lnk].a;
                if (st >= 0 && vm->ast[st].kind == AST_FUNC && vm->ast[st].str_ref)
                    eval_node(vm, ctx, st);
            }
        }
        for (s16 lnk = n->a; lnk >= 0 && !ctx->flow; lnk = vm->ast[lnk].b) {
            s16 st = vm->ast[lnk].a;
            if (st >= 0 && vm->ast[st].kind == AST_FUNC && vm->ast[st].str_ref) continue;
            exec_node(vm, ctx, st);
        }
        ctx->env = prev_env;
        if (alloc_scope && vm->func_gen == saved_fgen)
            vm->env_count = saved_envs;
        break;
    }
    case AST_VAR_DECL: {
        for (s16 d = node_idx; d >= 0 && !ctx->flow; d = vm->ast[d].b) {
            struct js_val iv = (vm->ast[d].a >= 0) ? eval_node(vm, ctx, vm->ast[d].a) : jv_undef();
            u8 dk = (u8)(vm->ast[d].op & 3);
            if (vm->ast[d].op & 12) {
                bind_destructured(vm, ctx, ctx->env, vm->ast[d].op, vm->ast[d].c, iv, dk == 0, dk == 2);
            } else {
                js_env_define(vm, ctx->env, vm->ast[d].str_ref, iv, dk == 0, dk == 2);
            }
        }
        break;
    }
    case AST_FUNC:
        eval_node(vm, ctx, node_idx);
        break;
    case AST_EXPR_STMT:
        eval_node(vm, ctx, n->a);
        break;
    case AST_IF:
        if (js_to_bool(vm, eval_node(vm, ctx, n->a))) exec_node(vm, ctx, n->b);
        else if (n->c >= 0) exec_node(vm, ctx, n->c);
        break;
    case AST_WHILE:
        if (n->op == 1) {
            do {
                exec_node(vm, ctx, n->b);
                if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
                if (ctx->flow) break;
            } while (check_budget(vm) && js_to_bool(vm, eval_node(vm, ctx, n->a)));
        } else {
            while (check_budget(vm) && js_to_bool(vm, eval_node(vm, ctx, n->a))) {
                exec_node(vm, ctx, n->b);
                if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
                if (ctx->flow) break;
            }
        }
        break;
    case AST_FOR: {
        s32 prev_env = ctx->env;
        ctx->env = js_alloc_env(vm, prev_env, 0);
        if (n->a >= 0) {
            if (vm->ast[n->a].kind == AST_VAR_DECL) exec_node(vm, ctx, n->a);
            else eval_node(vm, ctx, n->a);
        }
        s16 cond = (n->b >= 0) ? vm->ast[n->b].a : -1;
        s16 step = (n->b >= 0) ? vm->ast[n->b].b : -1;
        while (check_budget(vm)) {
            if (cond >= 0 && !js_to_bool(vm, eval_node(vm, ctx, cond))) break;
            exec_node(vm, ctx, n->c);
            if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
            if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
            if (ctx->flow) break;
            if (step >= 0) eval_node(vm, ctx, step);
        }
        ctx->env = prev_env;
        break;
    }
    case AST_FOR_ITER: {
        struct js_val it = eval_node(vm, ctx, n->a);
        s32 prev_env = ctx->env;
        if ((n->op & 1) == 0) { /* for..of */
            if (it.type == JV_OBJ && it.u.idx >= 0 && vm->objs[it.u.idx].kind == JOBJ_ARRAY) {
                s32 l = vm->objs[it.u.idx].arr_len;
                for (s32 i = 0; i < l && check_budget(vm); i++) {
                    ctx->env = js_alloc_env(vm, prev_env, 0);
                    struct js_val item = js_arr_get_idx(vm, it.u.idx, i);
                    if (n->op & 12) bind_destructured(vm, ctx, ctx->env, n->op, n->c, item, 0, 0);
                    else js_env_define(vm, ctx->env, n->str_ref, item, 0, 0);
                    exec_node(vm, ctx, n->b);
                    if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                    if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
                    if (ctx->flow) break;
                }
            } else if (it.type == JV_STR) {
                const char *s = js_get_str(vm, it.u.str_ref);
                int sl = js_strlen(s);
                for (int i = 0; i < sl && check_budget(vm); i++) {
                    ctx->env = js_alloc_env(vm, prev_env, 0);
                    js_env_define(vm, ctx->env, n->str_ref, js_mk_str(vm, s + i, 1), 0, 0);
                    exec_node(vm, ctx, n->b);
                    if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                    if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
                    if (ctx->flow) break;
                }
            }
        } else if (it.type == JV_OBJ && it.u.idx >= 0) { /* for..in */
            for (s32 p = vm->objs[it.u.idx].first_prop; p >= 0 && check_budget(vm); p = vm->props[p].next_prop) {
                if ((vm->props[p].key_ref & 0xC0000000u) == 0xC0000000u) continue;
                ctx->env = js_alloc_env(vm, prev_env, 0);
                js_env_define(vm, ctx->env, n->str_ref, js_mk_cstr(vm, js_get_str(vm, vm->props[p].key_ref)), 0, 0);
                exec_node(vm, ctx, n->b);
                if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                if (ctx->flow == FLOW_CONTINUE) ctx->flow = FLOW_NONE;
                if (ctx->flow) break;
            }
        }
        ctx->env = prev_env;
        break;
    }
    case AST_SWITCH: {
        struct js_val disc = eval_node(vm, ctx, n->a);
        int matched = 0;
        s16 def_case = -1;
        for (s16 cs = n->b; cs >= 0; cs = vm->ast[cs].c) {
            if (vm->ast[cs].a < 0) def_case = cs;
            else if (!matched && js_strict_eq(vm, disc, eval_node(vm, ctx, vm->ast[cs].a))) matched = 1;
            if (matched) {
                exec_node(vm, ctx, vm->ast[cs].b);
                if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                if (ctx->flow) break;
            }
        }
        if (!matched && def_case >= 0) {
            for (s16 cs = def_case; cs >= 0; cs = vm->ast[cs].c) {
                exec_node(vm, ctx, vm->ast[cs].b);
                if (ctx->flow == FLOW_BREAK) { ctx->flow = FLOW_NONE; break; }
                if (ctx->flow) break;
            }
        }
        break;
    }
    case AST_RETURN:
        ctx->flow_val = (n->a >= 0) ? eval_node(vm, ctx, n->a) : jv_undef();
        ctx->flow = FLOW_RETURN;
        break;
    case AST_BREAK:
        ctx->flow = FLOW_BREAK;
        break;
    case AST_CONTINUE:
        ctx->flow = FLOW_CONTINUE;
        break;
    case AST_THROW:
        ctx->flow_val = (n->a >= 0) ? eval_node(vm, ctx, n->a) : jv_undef();
        ctx->flow = FLOW_THROW;
        break;
    case AST_TRY: {
        exec_node(vm, ctx, n->a);
        if (ctx->flow == FLOW_THROW && n->b >= 0) {
            struct js_val err_v = ctx->flow_val;
            ctx->flow = FLOW_NONE;
            s32 prev_env = ctx->env;
            ctx->env = js_alloc_env(vm, prev_env, 0);
            if (n->str_ref) js_env_define(vm, ctx->env, n->str_ref, err_v, 0, 0);
            exec_node(vm, ctx, n->b);
            ctx->env = prev_env;
        }
        if (n->c >= 0) {
            u8 saved_flow = ctx->flow;
            struct js_val saved_val = ctx->flow_val;
            ctx->flow = FLOW_NONE;
            exec_node(vm, ctx, n->c);
            if (!ctx->flow) { ctx->flow = saved_flow; ctx->flow_val = saved_val; }
        }
        break;
    }
    default:
        eval_node(vm, ctx, node_idx);
        break;
    }

    ctx->depth--;
    vm->total_depth--;
}

/* ---- Public JS VM Setup, Script Execution, Events & Timers ---- */

static void bind_global_fn(struct js_vm *vm, const char *name, u8 bid)
{
    u32 nr = js_code_intern(vm, name, js_strlen(name));
    if (nr) js_env_define(vm, vm->global_env, nr, jv_builtin(bid, 0), 1, 0);
}

static void bind_global_val(struct js_vm *vm, const char *name, struct js_val v)
{
    u32 nr = js_code_intern(vm, name, js_strlen(name));
    if (nr) js_env_define(vm, vm->global_env, nr, v, 1, 0);
}

void js_vm_init(struct js_vm *vm, struct dom_doc *doc, struct layout_state *ls, int reset_storage)
{
    if (!vm) return;
    vm->doc = doc;
    vm->ls = ls;
    vm->tok_count = 0;
    vm->ast_count = 0;
    vm->code_used = 4; js_memset(vm->code_pool, 0, 8);
    vm->heap_str_used = 1; vm->heap_str[0] = 0;
    vm->func_gen = 0;
    vm->obj_prop_gen = 0;
    vm->obj_count = 0;
    vm->prop_count = 0;
    vm->env_count = 0;
    vm->arr_elem_used = 0;
    vm->location_obj = -1;
    vm->listener_hwm = 0;
    vm->timer_hwm = 0;
    vm->con_count = 0;
    vm->alert_msg[0] = 0;
    vm->scroll_req_pending = 0;
    vm->next_timer_id = 1;
    vm->total_depth = 0;
    if (!vm->rng_state) vm->rng_state = 0xA3811C0Du;

    js_memset(vm->intern_ht, 0, sizeof(vm->intern_ht));
    for (int i = 0; i < JS_GLOBAL_SLOTS; i++) vm->global_ht[i] = -1;
    js_memset(vm->ctx2d_inited, 0, sizeof(vm->ctx2d_inited));
    if (reset_storage || vm->magic != 0x4A53564Du) {
        js_memset(vm->storage, 0, sizeof(vm->storage));
    }
    vm->magic = 0x4A53564Du;

    vm->global_env = js_alloc_env(vm, -1, 1);

    /* Populate Global Browser & ES6 Standard Library Objects */
    bind_global_val(vm, "window", jv_dom(-2));
    bind_global_val(vm, "self", jv_dom(-2));
    bind_global_val(vm, "globalThis", jv_dom(-2));
    bind_global_val(vm, "document", jv_dom(-1));
    bind_global_val(vm, "NaN", jv_nan());
    bind_global_val(vm, "Infinity", jv_num(0x3FFFFFFFFFFFFFFFLL));

    bind_global_fn(vm, "alert", BI_ALERT);
    bind_global_fn(vm, "confirm", BI_CONFIRM);
    bind_global_fn(vm, "parseInt", BI_PARSE_INT);
    bind_global_fn(vm, "parseFloat", BI_PARSE_FLOAT);
    bind_global_fn(vm, "isNaN", BI_IS_NAN);
    bind_global_fn(vm, "isFinite", BI_IS_FINITE);
    bind_global_fn(vm, "Number", BI_NUM_CAST);
    bind_global_fn(vm, "Boolean", BI_BOOL_CAST);
    bind_global_fn(vm, "eval", BI_EVAL);
    bind_global_fn(vm, "encodeURIComponent", BI_ENC_URI);
    bind_global_fn(vm, "encodeURI", BI_ENC_URI);
    bind_global_fn(vm, "decodeURIComponent", BI_DEC_URI);
    bind_global_fn(vm, "decodeURI", BI_DEC_URI);
    bind_global_fn(vm, "setTimeout", BI_SET_TIMEOUT);
    bind_global_fn(vm, "setInterval", BI_SET_INTERVAL);
    bind_global_fn(vm, "clearTimeout", BI_CLEAR_TIMER);
    bind_global_fn(vm, "clearInterval", BI_CLEAR_TIMER);
    bind_global_fn(vm, "requestAnimationFrame", BI_RAF);
    bind_global_fn(vm, "cancelAnimationFrame", BI_CLEAR_TIMER);
    bind_global_fn(vm, "fetch", BI_FETCH);
    bind_global_fn(vm, "scrollTo", BI_SCROLL_TO);
    bind_global_fn(vm, "scrollBy", BI_SCROLL_BY);
    bind_global_fn(vm, "getComputedStyle", BI_GET_COMP_STYLE);

    /* console */
    s32 con = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, con, "log", jv_builtin(BI_CON_LOG, 0));
    js_obj_set_key(vm, con, "info", jv_builtin(BI_CON_LOG, 0));
    js_obj_set_key(vm, con, "debug", jv_builtin(BI_CON_LOG, 0));
    js_obj_set_key(vm, con, "warn", jv_builtin(BI_CON_WARN, 0));
    js_obj_set_key(vm, con, "error", jv_builtin(BI_CON_ERR, 0));
    js_obj_set_key(vm, con, "clear", jv_builtin(BI_CON_CLEAR, 0));
    struct js_val conv = {JV_OBJ, 0, 0, {0}}; conv.u.idx = con;
    bind_global_val(vm, "console", conv);

    /* Math */
    s32 mth = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, mth, "PI", jv_num(31416LL));
    js_obj_set_key(vm, mth, "E", jv_num(27183LL));
    js_obj_set_key(vm, mth, "abs", jv_builtin(BI_MATH_ABS, 0));
    js_obj_set_key(vm, mth, "sign", jv_builtin(BI_MATH_SIGN, 0));
    js_obj_set_key(vm, mth, "min", jv_builtin(BI_MATH_MIN, 0));
    js_obj_set_key(vm, mth, "max", jv_builtin(BI_MATH_MAX, 0));
    js_obj_set_key(vm, mth, "floor", jv_builtin(BI_MATH_FLOOR, 0));
    js_obj_set_key(vm, mth, "trunc", jv_builtin(BI_MATH_FLOOR, 0));
    js_obj_set_key(vm, mth, "ceil", jv_builtin(BI_MATH_CEIL, 0));
    js_obj_set_key(vm, mth, "round", jv_builtin(BI_MATH_ROUND, 0));
    js_obj_set_key(vm, mth, "sqrt", jv_builtin(BI_MATH_SQRT, 0));
    js_obj_set_key(vm, mth, "pow", jv_builtin(BI_MATH_POW, 0));
    js_obj_set_key(vm, mth, "sin", jv_builtin(BI_MATH_SIN, 0));
    js_obj_set_key(vm, mth, "cos", jv_builtin(BI_MATH_COS, 0));
    js_obj_set_key(vm, mth, "hypot", jv_builtin(BI_MATH_HYPOT, 0));
    js_obj_set_key(vm, mth, "random", jv_builtin(BI_MATH_RAND, 0));
    struct js_val mthv = {JV_OBJ, 0, 0, {0}}; mthv.u.idx = mth;
    bind_global_val(vm, "Math", mthv);

    /* JSON, Object, Array, String, Date, Performance */
    s32 jsn = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, jsn, "parse", jv_builtin(BI_JSON_PARSE, 0));
    js_obj_set_key(vm, jsn, "stringify", jv_builtin(BI_JSON_STRINGIFY, 0));
    struct js_val jsnv = {JV_OBJ, 0, 0, {0}}; jsnv.u.idx = jsn;
    bind_global_val(vm, "JSON", jsnv);

    s32 objc = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, objc, "keys", jv_builtin(BI_OBJ_KEYS, 0));
    js_obj_set_key(vm, objc, "values", jv_builtin(BI_OBJ_VALUES, 0));
    js_obj_set_key(vm, objc, "entries", jv_builtin(BI_OBJ_ENTRIES, 0));
    js_obj_set_key(vm, objc, "fromEntries", jv_builtin(BI_OBJ_FROM_ENTRIES, 0));
    js_obj_set_key(vm, objc, "hasOwn", jv_builtin(BI_OBJ_HAS_OWN, 0));
    js_obj_set_key(vm, objc, "assign", jv_builtin(BI_OBJ_ASSIGN, 0));
    struct js_val objcv = {JV_OBJ, 0, 0, {0}}; objcv.u.idx = objc;
    bind_global_val(vm, "Object", objcv);

    s32 arrc = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, arrc, "isArray", jv_builtin(BI_ARR_IS_ARRAY, 0));
    js_obj_set_key(vm, arrc, "from", jv_builtin(BI_ARR_FROM, 0));
    struct js_val arrcv = {JV_OBJ, 0, 0, {0}}; arrcv.u.idx = arrc;
    bind_global_val(vm, "Array", arrcv);

    bind_global_fn(vm, "String", BI_STR_CAST);

    s32 dtc = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, dtc, "now", jv_builtin(BI_DATE_NOW, 0));
    struct js_val dtcv = {JV_OBJ, 0, 0, {0}}; dtcv.u.idx = dtc;
    bind_global_val(vm, "Date", dtcv);
    bind_global_val(vm, "performance", dtcv);

    /* localStorage & sessionStorage */
    s32 ls_obj = js_alloc_obj(vm, JOBJ_PLAIN);
    js_obj_set_key(vm, ls_obj, "getItem", jv_builtin(BI_LS_GET, 0));
    js_obj_set_key(vm, ls_obj, "setItem", jv_builtin(BI_LS_SET, 0));
    js_obj_set_key(vm, ls_obj, "removeItem", jv_builtin(BI_LS_REM, 0));
    js_obj_set_key(vm, ls_obj, "clear", jv_builtin(BI_LS_CLEAR, 0));
    struct js_val lsv = {JV_OBJ, 0, 0, {0}}; lsv.u.idx = ls_obj;
    bind_global_val(vm, "localStorage", lsv);
    bind_global_val(vm, "sessionStorage", lsv);

    /* navigator & location */
    s32 nav = js_alloc_obj(vm, JOBJ_PLAIN);
    s32 langs = js_alloc_obj(vm, JOBJ_ARRAY);
    if (langs >= 0) {
        js_arr_set_idx(vm, langs, 0, js_mk_cstr(vm, "en-US"));
        js_arr_set_idx(vm, langs, 1, js_mk_cstr(vm, "pl-PL"));
    }
    struct js_val langsv = {JV_OBJ, 0, 0, {0}}; langsv.u.idx = langs;
    js_obj_set_key(vm, nav, "userAgent", js_mk_cstr(vm, WEB_USER_AGENT));
    js_obj_set_key(vm, nav, "language", js_mk_cstr(vm, "en-US"));
    js_obj_set_key(vm, nav, "languages", langsv);
    js_obj_set_key(vm, nav, "onLine", jv_bool(1));
    struct js_val navv = {JV_OBJ, 0, 0, {0}}; navv.u.idx = nav;
    bind_global_val(vm, "navigator", navv);

    s32 loc = js_alloc_obj(vm, JOBJ_PLAIN);
    vm->location_obj = loc;
    const char *burl = doc ? doc->base_url : "about:blank";
    char host[160]; web_url_host(burl, host, sizeof(host));
    js_obj_set_key(vm, loc, "href", js_mk_cstr(vm, burl));
    js_obj_set_key(vm, loc, "hostname", js_mk_cstr(vm, host));
    js_obj_set_key(vm, loc, "host", js_mk_cstr(vm, host));
    js_obj_set_key(vm, loc, "reload", jv_builtin(BI_LOC_RELOAD, 0));
    js_obj_set_key(vm, loc, "assign", jv_builtin(BI_LOC_ASSIGN, 0));
    js_obj_set_key(vm, loc, "replace", jv_builtin(BI_LOC_ASSIGN, 0));
    struct js_val locv = {JV_OBJ, 0, 0, {0}}; locv.u.idx = loc;
    bind_global_val(vm, "location", locv);
}

void js_vm_set_poll(struct js_vm *vm, int (*poll_fn)(void))
{
    if (vm) vm->poll_fn = poll_fn;
}

void js_vm_set_navigate(struct js_vm *vm, void (*nav_fn)(void *ctx, const char *url), void *ctx)
{
    if (!vm) return;
    vm->nav_fn = nav_fn;
    vm->nav_ctx = ctx;
}

void js_vm_set_viewport(struct js_vm *vm, int vp_w, int vp_h, int scroll_x, int scroll_y)
{
    if (!vm) return;
    vm->vp_w = vp_w;
    vm->vp_h = vp_h;
    vm->scroll_x = scroll_x;
    vm->scroll_y = scroll_y;
}

int js_vm_consume_scroll_req(struct js_vm *vm, int *out_x, int *out_y)
{
    if (!vm || !vm->scroll_req_pending) return 0;
    vm->scroll_req_pending = 0;
    *out_x = vm->req_scroll_x;
    *out_y = vm->req_scroll_y;
    return 1;
}

int js_eval(struct js_vm *vm, const char *src, u32 len, const char *filename)
{
    if (!vm || !src || len == 0) return 1;
    (void)filename;
    if (len > 256 * 1024) len = 256 * 1024;
    if (vm->tok_count + 4096 >= JS_MAX_TOKENS || vm->ast_count + 4096 >= JS_MAX_AST ||
        vm->code_used + len + 1024 >= JS_CODE_POOL_CAP) {
        js_console_append(vm, 1, "[js] script skipped: arena full");
        return 0;
    }

    u32 tend = 0;
    u32 tstart = js_tokenize(vm, src, len, &tend);
    s16 prog = js_parse_program(vm, tstart, tend);
    if (prog < 0) {
        js_console_append(vm, 2, "[js] syntax error in script");
        return 0;
    }

    vm->step_budget = 150000;
    struct exec_ctx ctx = {vm->global_env, jv_dom(-2), FLOW_NONE, jv_undef(), 0};
    exec_node(vm, &ctx, prog);
    if (ctx.flow == FLOW_THROW) {
        char emsg[128] = "Uncaught: ";
        js_val_to_cstr(vm, ctx.flow_val, emsg + 10, sizeof(emsg) - 10);
        js_console_append(vm, 2, emsg);
        return 0;
    }
    return 1;
}

int js_eval_script_node(struct js_vm *vm, int script_node, const char *ext_src, u32 ext_len)
{
    if (!vm || !vm->doc || script_node <= 0) return 0;
    const char *tp = dom_attr_get(vm->doc, script_node, "type");
    if (tp && tp[0] &&
        js_strncasecmp(tp, "text/javascript", 15) != 0 &&
        js_strncasecmp(tp, "application/javascript", 22) != 0 &&
        js_strncasecmp(tp, "module", 6) != 0) {
        /* Skip application/ld+json, importmap, template data blocks! */
        return 1;
    }
    if (ext_src && ext_len > 0) {
        return js_eval(vm, ext_src, ext_len, "external.js");
    }
    for (int c = vm->doc->nodes[script_node].first_child; c >= 0; c = vm->doc->nodes[c].next_sib) {
        if (vm->doc->nodes[c].type == DOM_TEXT) {
            const char *code = dom_str(vm->doc, vm->doc->nodes[c].name_or_text);
            js_eval(vm, code, (u32)js_strlen(code), "inline.js");
        }
    }
    return 1;
}

void js_fire_load_events(struct js_vm *vm)
{
    if (!vm || !vm->doc) return;
    js_dispatch_event(vm, -1, "DOMContentLoaded", 0, 0, 0, "", 0);
    if (vm->doc->body_node > 0) {
        const char *ol = dom_attr_get(vm->doc, vm->doc->body_node, "onload");
        if (ol && ol[0]) js_eval(vm, ol, (u32)js_strlen(ol), "body.onload");
    }
    js_dispatch_event(vm, -2, "load", 0, 0, 0, "", 0);
}

void js_run_document_scripts(struct js_vm *vm)
{
    if (!vm || !vm->doc) return;
    u32 initial_count = vm->doc->node_count;
    for (u32 i = 1; i < initial_count && i < vm->doc->node_count; i++) {
        if (vm->doc->nodes[i].type == DOM_ELEMENT && vm->doc->nodes[i].tag == TAG_SCRIPT) {
            if (!dom_attr_has(vm->doc, (int)i, "src"))
                js_eval_script_node(vm, (int)i, 0, 0);
        }
    }
    js_fire_load_events(vm);
}

int js_dispatch_event(struct js_vm *vm, int target_node, const char *type,
                      int client_x, int client_y, int button, const char *key_name, int key_code)
{
    if (!vm || !type || !type[0]) return 0;

    s32 ev = js_alloc_obj(vm, JOBJ_PLAIN);
    if (ev < 0) return 0;
    js_obj_set_key(vm, ev, "type", js_mk_cstr(vm, type));
    js_obj_set_key(vm, ev, "target", jv_dom(target_node));
    js_obj_set_key(vm, ev, "clientX", jv_int(client_x));
    js_obj_set_key(vm, ev, "clientY", jv_int(client_y));
    js_obj_set_key(vm, ev, "button", jv_int(button));
    js_obj_set_key(vm, ev, "which", jv_int(key_code ? key_code : button + 1));
    js_obj_set_key(vm, ev, "keyCode", jv_int(key_code));
    js_obj_set_key(vm, ev, "key", js_mk_cstr(vm, key_name ? key_name : ""));
    js_obj_set_key(vm, ev, "defaultPrevented", jv_bool(0));
    js_obj_set_key(vm, ev, "_stopped", jv_bool(0));
    js_obj_set_key(vm, ev, "preventDefault", jv_builtin(BI_EV_PREVENT, (s16)ev));
    js_obj_set_key(vm, ev, "stopPropagation", jv_builtin(BI_EV_STOP, (s16)ev));

    if (target_node > 0 && vm->doc && (u32)target_node < vm->doc->node_count) {
        const struct dom_node *tn = &vm->doc->nodes[target_node];
        js_obj_set_key(vm, ev, "offsetX", jv_int(client_x + vm->scroll_x - tn->box_x));
        js_obj_set_key(vm, ev, "offsetY", jv_int(client_y + vm->scroll_y - tn->box_y));
    }

    struct js_val ev_val = {JV_OBJ, 0, 0, {0}};
    ev_val.u.idx = ev;

    /* Build propagation path: target -> ancestors -> document (-1) -> window (-2) */
    int path[64], plen = 0;
    if (target_node > 0 && vm->doc) {
        for (int cur = target_node; cur > 0 && plen < 60; cur = vm->doc->nodes[cur].parent)
            path[plen++] = cur;
        path[plen++] = -1;
        path[plen++] = -2;
    } else {
        path[plen++] = target_node;
    }

    char attr_name[32] = "on";
    int tl = js_strlen(type);
    if (tl > 28) tl = 28;
    for (int k = 0; k < tl; k++) attr_name[2 + k] = (char)js_tolower((u8)type[k]);
    attr_name[2 + tl] = 0;

    vm->step_budget = 120000;

    for (int pi = 0; pi < plen; pi++) {
        int cur = path[pi];
        js_obj_set_key(vm, ev, "currentTarget", jv_dom(cur));

        /* 1. Inline HTML attribute e.g. onclick="doThing(event)" */
        if (cur > 0 && vm->doc) {
            const char *inl = dom_attr_get(vm->doc, cur, attr_name);
            if (inl && inl[0]) {
                u32 tend = 0;
                u32 tstart = js_tokenize(vm, inl, (u32)js_strlen(inl), &tend);
                s16 prog = js_parse_program(vm, tstart, tend);
                if (prog >= 0) {
                    s32 h_env = js_alloc_env(vm, vm->global_env, 1);
                    u32 ev_ref = js_code_intern(vm, "event", 5);
                    if (ev_ref) js_env_define(vm, h_env, ev_ref, ev_val, 1, 0);
                    struct exec_ctx hctx = {h_env, jv_dom(cur), FLOW_NONE, jv_undef(), 0};
                    exec_node(vm, &hctx, prog);
                    if (hctx.flow == FLOW_RETURN && hctx.flow_val.type == JV_BOOL && !hctx.flow_val.u.num)
                        js_obj_set_key(vm, ev, "defaultPrevented", jv_bool(1));
                }
            }
        }

        /* 2. Registered JS listeners (`addEventListener` / `el.onclick = fn`) */
        for (int i = 0; i < vm->listener_hwm; i++) {
            if (vm->listeners[i].used && vm->listeners[i].target_node == cur &&
                js_strncasecmp(vm->listeners[i].type, type, 23) == 0) {
                struct js_val ret = js_call_fn(vm, vm->listeners[i].fn, jv_dom(cur), 1, &ev_val);
                if (vm->listeners[i].used == 2 && ret.type == JV_BOOL && !ret.u.num)
                    js_obj_set_key(vm, ev, "defaultPrevented", jv_bool(1));
            }
        }

        int f = 0;
        if (js_to_bool(vm, js_obj_get_key(vm, ev, "_stopped", &f))) break;
        /* Non-bubbling load event stops at target */
        if (js_strncasecmp(type, "load", 4) == 0) break;
    }

    int f = 0;
    return js_to_bool(vm, js_obj_get_key(vm, ev, "defaultPrevented", &f));
}

int js_tick_timers(struct js_vm *vm, u32 now_ms32)
{
    if (!vm) return 0;
    vm->last_tick_ms = now_ms32;
    int fired = 0;
    for (int i = 0; i < vm->timer_hwm; i++) {
        if (!vm->timers[i].used) continue;
        if ((s32)(now_ms32 - vm->timers[i].due_ms) >= 0) {
            struct js_val fn = vm->timers[i].fn;
            if (vm->timers[i].is_interval) {
                vm->timers[i].due_ms = now_ms32 + vm->timers[i].interval_ms;
            } else {
                vm->timers[i].used = 0;
            }
            vm->step_budget = 80000;
            struct js_val ts = jv_int((s32)(now_ms32 & 0x7FFFFFFFu));
            js_call_fn(vm, fn, jv_dom(-2), 1, &ts);
            fired++;
            if (fired >= 8) break; /* bound per-frame timer work so UI stays 60fps responsive */
        }
    }
    return fired;
}

int js_has_active_timers(const struct js_vm *vm)
{
    if (!vm) return 0;
    for (int i = 0; i < vm->timer_hwm; i++) if (vm->timers[i].used) return 1;
    return 0;
}

int js_console_count(const struct js_vm *vm) { return vm ? vm->con_count : 0; }

const char *js_console_line(const struct js_vm *vm, int idx, u8 *out_level)
{
    if (!vm || idx < 0 || idx >= vm->con_count) return "";
    if (out_level) *out_level = vm->con_levels[idx];
    return vm->con_lines[idx];
}

void js_console_clear(struct js_vm *vm) { if (vm) vm->con_count = 0; }
const char *js_last_alert(const struct js_vm *vm) { return vm ? vm->alert_msg : ""; }
void js_clear_alert(struct js_vm *vm) { if (vm) vm->alert_msg[0] = 0; }
