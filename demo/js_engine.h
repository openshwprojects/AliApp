/* js_engine.h: Embedded ES6-subset JavaScript interpreter, DOM & Event bindings,
   timers (setTimeout/setInterval/requestAnimationFrame), fetch/XHR, localStorage,
   and <canvas> 2D context for AliBrowser.
   Zero static .bss, zero floating-point, zero libgcc 64-bit division:
   8 MB arena lives at JS_ARENA_PHYS (0x03500000). */
#ifndef DEMO_JS_ENGINE_H
#define DEMO_JS_ENGINE_H

#include "html_dom.h"
#include "css_layout.h"

#define JS_ARENA_PHYS  0x03500000u
#define JS_ARENA_SIZE  0x00800000u   /* 8 MB */

#define JS_CONSOLE_LINES 64
#define JS_CONSOLE_COLS  120

struct js_vm;

/* Access the 8 MB high-RAM JS VM arena */
struct js_vm *js_vm_arena(void);

/* Initialize VM for a newly loaded document (preserving localStorage across same-session navigations if reset_storage=0) */
void js_vm_init(struct js_vm *vm, struct dom_doc *doc, struct layout_state *ls, int reset_storage);

/* Optional poll callback invoked every 4096 VM steps (feeds watchdog / checks cancel; return !=0 to abort script) */
void js_vm_set_poll(struct js_vm *vm, int (*poll_fn)(void));

/* Optional navigation callback when JS sets `window.location = url` */
void js_vm_set_navigate(struct js_vm *vm, void (*nav_fn)(void *ctx, const char *url), void *ctx);

/* Update viewport & scroll metrics exposed on `window` */
void js_vm_set_viewport(struct js_vm *vm, int vp_w, int vp_h, int scroll_x, int scroll_y);
int  js_vm_consume_scroll_req(struct js_vm *vm, int *out_x, int *out_y);

/* Evaluate a JavaScript source string; returns 1 on success, 0 on syntax/runtime error (logged to JS console) */
int  js_eval(struct js_vm *vm, const char *src, u32 len, const char *filename);

/* Execute all inline <script> tags in `doc` (or a single <script> node) and fire DOMContentLoaded + window.onload */
void js_run_document_scripts(struct js_vm *vm);
int  js_eval_script_node(struct js_vm *vm, int script_node, const char *ext_src, u32 ext_len);
void js_fire_load_events(struct js_vm *vm);

/* Dispatch DOM events (with bubbling & inline on* attribute support).
   Returns 1 if `event.preventDefault()` was called by any handler, else 0. */
int  js_dispatch_event(struct js_vm *vm, int target_node, const char *type,
                       int client_x, int client_y, int button, const char *key_name, int key_code);

/* Service due setTimeout / setInterval / requestAnimationFrame callbacks; returns number of callbacks run */
int  js_tick_timers(struct js_vm *vm, u32 now_ms32);
int  js_has_active_timers(const struct js_vm *vm);

/* Console log & alert banner inspection for DevTools UI */
int         js_console_count(const struct js_vm *vm);
const char *js_console_line(const struct js_vm *vm, int idx, u8 *out_level);
void        js_console_clear(struct js_vm *vm);
const char *js_last_alert(const struct js_vm *vm);
void        js_clear_alert(struct js_vm *vm);

#endif
