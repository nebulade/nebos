/* Browser bindings for the page JavaScript engine (QuickJS, driven through
 * the MuJS-style stack API in js_mu.c): the DOM layer (interned node wrappers,
 * attributes, query selectors, classList/dataset/style, innerHTML, timers)
 * plus document/window/location/navigator globals. */

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ucmd_lib.h"
#include "browser_html.h"
#include "js_browser.h"
#include "js_mu.h"

/* Wall-clock budget per script/handler/timer entry, in milliseconds.  It is
 * reset before every entry; a runaway loop becomes a catchable
 * "interrupted" exception instead of a frozen browser.  A framework
 * bootstrap (AngularJS rendering ~300 cards) needs several seconds on a
 * slow CPU, so the budget is generous. */
#define JS_RUN_LIMIT 20000
/* Component frameworks schedule a zero-delay timer per element (heise's
 * base component awaits setTimeout(0) in every connectedCallback): a full
 * table silently drops timers and those components never start. */
#define JS_TIMERS 1024
#define JS_TIMERS_PER_TICK 32

struct js_timer {
	int used;
	int repeat;
	unsigned int deadline;
	unsigned int interval;
	char ref[32];
};

static struct js_timer timers[JS_TIMERS];

static js_State *J;
static struct br_doc *D;
static struct js_browser_host host;
static const char *current_url;
static jmp_buf panic_env;
static int panic_armed;

static void report_top(js_State *state);
static void scripts_inserted(unsigned int handle);
static void scripts_mark_done(unsigned int node);
static void scripts_run_queued(void);
static void document_cookie_get(js_State *state);
static void document_cookie_set(js_State *state);
#define DYN_SCRIPT_MAX 64
static unsigned int dyn_scripts[DYN_SCRIPT_MAX];        /* node indexes */
static int ndyn_scripts;

static void report_cb(js_State *state, const char *message)
{
	(void)state;
	if (host.report)
		host.report(message);
}

static void panic_cb(js_State *state)
{
	if (panic_armed)
		longjmp(panic_env, 1);
	if (js_isobject(state, -1))
		report_top(state);
	else if (host.report)
		host.report(js_trystring(state, -1,
			"uncaught JavaScript exception"));
	if (host.report)
		host.report("uncaught JavaScript exception");
}

static unsigned int node_of(void *p)
{
	return (unsigned int)(uintptr_t)p - 1;
}

static int node_is_media(unsigned int node)
{
	return D && node < D->nnode && D->nodes[node].type == BR_NODE_ELEM &&
	       (D->nodes[node].tag == BR_TAG_AUDIO ||
		D->nodes[node].tag == BR_TAG_VIDEO);
}

static int node_has(js_State *state, void *p, const char *name);
static int node_put(js_State *state, void *p, const char *name);
static int node_delete(js_State *state, void *p, const char *name);
static void push_resolved_attr(js_State *state, unsigned int node,
			       const char *name);
static void push_element_url(js_State *state, unsigned int node,
			     const char *name);
static void rellist_supports(js_State *state);
static void push_query_array(js_State *state, unsigned int root,
			     const char *selector);
static void node_push_text(js_State *state, unsigned int node);
static void url_resolve(const char *base, const char *rel,
			char *out, unsigned int cap);
static int hash_pending;
/* Set by every DOM mutation (host.changed is wrapped): the tick then lets
 * the prelude upgrade/connect new Custom Elements. */
static int dom_dirty;
static void (*host_changed_orig)(void);

static void dom_changed(void)
{
	dom_dirty = 1;
	if (host_changed_orig)
		host_changed_orig();
}

static int node_parent_idx(unsigned int node);

/* One wrapper per DOM node: the same element must have the same object
 * identity on every access, or library caches (jQuery expando data, Sizzle)
 * silently split into disconnected copies. */
static void push_node(js_State *state, unsigned int handle)
{
	char key[24];

	if (!handle) {
		js_pushnull(state);
		return;
	}
	snprintf(key, sizeof(key), "jsonnode_%u", handle);
	js_getregistry(state, key);
	if (!js_isundefined(state, -1))
		return;
	js_pop(state, 1);
	/* js_newuserdatax() pops a prototype from the top.  Wrappers inherit
	 * from Object.prototype like real DOM nodes (toString/hasOwnProperty;
	 * Angular calls node.toString() to sniff SVG). */
	js_getregistry(state, "nodeproto");
	js_newuserdatax(state, "node", (void *)(uintptr_t)handle,
			node_has, node_put, node_delete, 0);
	js_copy(state, -1);
	js_setregistry(state, key);
}

static unsigned int arg_node(js_State *state, int idx)
{
	if (!js_isuserdata(state, idx, "node"))
		js_typeerror(state, "not a DOM node");
	return (unsigned int)(uintptr_t)js_touserdata(state, idx, "node");
}

static void def_func_data(js_State *state, const char *name,
			  js_CFunction fn, int length, unsigned int handle)
{
	js_newcfunctionx(state, fn, name, length,
			 (void *)(uintptr_t)handle, 0);
	js_setproperty(state, -2, name);
}

static void def_func(js_State *state, const char *name,
		     js_CFunction fn, int length)
{
	js_newcfunction(state, fn, name, length);
	js_setproperty(state, -2, name);
}

static void def_global_func(js_State *state, const char *name,
			    js_CFunction fn, int length)
{
	js_newcfunction(state, fn, name, length);
	js_defglobal(state, name, JS_DONTENUM);
}

static void push_func_data(js_State *state, const char *name,
			   js_CFunction fn, int length, unsigned int handle)
{
	js_newcfunctionx(state, fn, name, length,
			 (void *)(uintptr_t)handle, 0);
}

static const char *node_attr(unsigned int node, const char *name)
{
	return br_find_attr(D, node, name);
}

static void push_attr(js_State *state, unsigned int node, const char *name,
		      int null_if_missing)
{
	const char *s = node_attr(node, name);

	if (s)
		js_pushstring(state, s);
	else if (null_if_missing)
		js_pushnull(state);
	else
		js_pushstring(state, "");
}

static unsigned int node_name(unsigned int node, char *buf, unsigned int cap)
{
	struct br_node *n;
	const char *s;
	unsigned int i = 0;

	if (!D || node >= D->nnode || cap == 0)
		return 0;
	n = &D->nodes[node];
	if (n->type == BR_NODE_TEXT)
		s = "#text";
	else if (n->type == BR_NODE_COMMENT)
		s = "#comment";
	else if (n->type == BR_NODE_FRAGMENT)
		s = "#document-fragment";
	else if (n->tag == BR_TAG_UNKNOWN && n->name_off)
		s = D->attrs + n->name_off;
	else
		s = br_tag_name(n->tag);
	while (s && *s && i + 1 < cap) {
		char c = *s++;
		/* "#text"/"#comment" stay lower case; element names are
		 * upper case in an HTML document. */
		if (c >= 'a' && c <= 'z' && n->type == BR_NODE_ELEM)
			c = (char)(c - 'a' + 'A');
		buf[i++] = c;
	}
	buf[i] = '\0';
	return i;
}

/* ---- DOM events ------------------------------------------------------- *
 *
 * Listeners live in a fixed table, one entry per (target, type, callback)
 * registration, and callbacks are retained through the engine registry.  The
 * dispatcher walks the parent chain for bubbling and runs one listener at a
 * time so a handler can safely mutate the tree.  `preventDefault` is tracked
 * per dispatch in a small event-state table and mirrored onto the event
 * object, so a submit handler can cancel the browser's default action. */

#define JS_LISTENERS      2048
#define JS_EVENT_SLOTS       8
#define JS_EVENT_TEMPLATES  16

#define JS_TARGET_WINDOW   0xFFFFFFF0u
#define JS_TARGET_DOCUMENT 0xFFFFFFF1u

struct js_listener {
	unsigned char used;
	unsigned char capture;
	unsigned char once;
	unsigned int target;
	char type[24];
	char ref[32];
};

struct js_event_state {
	int used;
	int prevented;
	int stopped;
	int immediate;
	char objref[32];
};

struct js_template {
	int used;
	char ref[32];
};

static struct js_listener listeners[JS_LISTENERS];
static struct js_event_state events[JS_EVENT_SLOTS];
static struct js_template event_templates[JS_EVENT_TEMPLATES];

static void push_event_target(js_State *state, unsigned int target)
{
	if (target == JS_TARGET_WINDOW)
		js_pushglobal(state);
	else if (target == JS_TARGET_DOCUMENT)
		js_getglobal(state, "document");
	else
		push_node(state, target + 1);
}

static void obj_set(js_State *state, int idx, const char *name)
{
	/* The value was just pushed, so a negative object index moved down. */
	if (idx < 0)
		idx--;
	js_setproperty(state, idx, name);
}

static void obj_set_string(js_State *state, int idx, const char *name,
			   const char *value)
{
	js_pushstring(state, value ? value : "");
	obj_set(state, idx, name);
}

static void obj_set_bool(js_State *state, int idx, const char *name, int value)
{
	js_pushboolean(state, value != 0);
	obj_set(state, idx, name);
}

static int event_slot(js_State *state)
{
	int slot = (int)(uintptr_t)js_currentfunctiondata(state);

	if (slot < 0 || slot >= JS_EVENT_SLOTS)
		return -1;
	return slot;
}

static void event_preventdefault(js_State *state)
{
	int slot = event_slot(state);

	if (slot >= 0) {
		struct js_event_state *ev = &events[slot];

		ev->prevented = 1;
		if (ev->objref[0]) {
			js_getregistry(state, ev->objref);
			if (js_isobject(state, -1)) {
				js_pushboolean(state, 1);
				js_setproperty(state, -2, "defaultPrevented");
			}
			js_pop(state, 1);
		}
	}
	js_pushundefined(state);
}

static void event_stoppropagation(js_State *state)
{
	int slot = event_slot(state);

	if (slot >= 0)
		events[slot].stopped = 1;
	js_pushundefined(state);
}

static void event_stopimmediate(js_State *state)
{
	int slot = event_slot(state);

	if (slot >= 0) {
		events[slot].stopped = 1;
		events[slot].immediate = 1;
	}
	js_pushundefined(state);
}

/* Event-object field helpers.  Every dispatch owns a registry key for its
 * event object so preventDefault can update the object without access to
 * `this` (the stack API has no this accessor). */
static void ev_set_string(js_State *state, int slot, const char *name,
			  const char *value)
{
	js_getregistry(state, events[slot].objref);
	js_pushstring(state, value ? value : "");
	js_setproperty(state, -2, name);
	js_pop(state, 1);
}

static void ev_set_bool(js_State *state, int slot, const char *name, int value)
{
	js_getregistry(state, events[slot].objref);
	js_pushboolean(state, value != 0);
	js_setproperty(state, -2, name);
	js_pop(state, 1);
}

static void ev_set_number(js_State *state, int slot, const char *name,
			  double value)
{
	js_getregistry(state, events[slot].objref);
	js_pushnumber(state, value);
	js_setproperty(state, -2, name);
	js_pop(state, 1);
}

static void ev_set_target(js_State *state, int slot, const char *name,
			  unsigned int target)
{
	js_getregistry(state, events[slot].objref);
	push_event_target(state, target);
	js_setproperty(state, -2, name);
	js_pop(state, 1);
}

static int ev_get_bool(js_State *state, int slot, const char *name, int def)
{
	int rv = def;

	js_getregistry(state, events[slot].objref);
	js_getproperty(state, -1, name);
	if (js_isboolean(state, -1))
		rv = js_toboolean(state, -1);
	js_pop(state, 2);
	return rv;
}

static void ev_get_string(js_State *state, int slot, const char *name,
			  char *out, int cap, const char *def)
{
	const char *s = def ? def : "";
	int n = 0;

	js_getregistry(state, events[slot].objref);
	js_getproperty(state, -1, name);
	if (js_isstring(state, -1))
		s = js_tostring(state, -1);
	while (s[n] && n + 1 < cap) {
		out[n] = s[n];
		n++;
	}
	out[n] = '\0';
	js_pop(state, 2);
}

static void event_bind_methods(js_State *state, int slot)
{
	js_getregistry(state, events[slot].objref);
	def_func_data(state, "preventDefault", event_preventdefault, 0,
		      (unsigned int)slot);
	def_func_data(state, "stopPropagation", event_stoppropagation, 0,
		      (unsigned int)slot);
	def_func_data(state, "stopImmediatePropagation", event_stopimmediate, 0,
		      (unsigned int)slot);
	js_pop(state, 1);
}

/* The event object is on top of the stack; move it into the registry and
 * fill in the standard fields. */
static int event_prepare(js_State *state, unsigned int target)
{
	int slot;

	for (slot = 0; slot < JS_EVENT_SLOTS; slot++)
		if (!events[slot].used)
			break;
	if (slot == JS_EVENT_SLOTS)
		return -1;
	events[slot].used = 1;
	events[slot].prevented = 0;
	events[slot].stopped = 0;
	events[slot].immediate = 0;
	snprintf(events[slot].objref, sizeof(events[slot].objref),
		 "jseventobj_%d", slot);
	js_setregistry(state, events[slot].objref);

	ev_set_bool(state, slot, "defaultPrevented", 0);
	ev_set_bool(state, slot, "isTrusted", 0);
	ev_set_number(state, slot, "timeStamp", (double)u_ticks_ms());
	ev_set_target(state, slot, "target", target);
	ev_set_target(state, slot, "currentTarget", target);
	ev_set_number(state, slot, "eventPhase", 2);
	event_bind_methods(state, slot);
	return slot;
}

static int listener_call(js_State *state, const struct js_listener *l,
			 int slot, unsigned int current_target)
{
	js_getregistry(state, l->ref);
	if (!js_iscallable(state, -1)) {
		/* An EventListener object: call its handleEvent with the
		 * object as `this`. */
		if (!js_isobject(state, -1)) {
			js_pop(state, 1);
			return 0;
		}
		js_getproperty(state, -1, "handleEvent");
		if (!js_iscallable(state, -1)) {
			js_pop(state, 2);
			return 0;
		}
		js_rot2(state);
	} else {
		push_event_target(state, current_target);
	}
	js_getregistry(state, events[slot].objref);
	if (js_pcall(state, 1)) {
		report_top(state);
		return 0;
	}
	js_pop(state, 1);
	return 1;
}

static void listener_phase(js_State *state, unsigned int target,
			   const char *type, int phase, int slot)
{
	int i;

	for (i = 0; i < JS_LISTENERS; i++) {
		struct js_listener *l = &listeners[i];

		if (!l->used || l->target != target ||
		    strcmp(l->type, type) != 0)
			continue;
		if (phase == 1 && !l->capture)
			continue;
		if (phase == 2 && l->capture)
			continue;
		ev_set_target(state, slot, "currentTarget", target);
		if (l->once) {
			/* Dropped before the call, so a handler that
			 * re-dispatches cannot run it twice. */
			struct js_listener tmp = *l;

			l->used = 0;
			listener_call(state, &tmp, slot, target);
			js_unref(state, tmp.ref);
		} else {
			listener_call(state, l, slot, target);
		}
		if (events[slot].immediate)
			return;
	}
}

/* supplied_idx: 0 creates a fresh object, otherwise it is the argument
 * index of an Event supplied by JavaScript.  Leaves a boolean result. */
static void inline_attr_decode(const char *s, char *d, unsigned int cap)
{
	unsigned int i = 0, n = 0;

	while (s && s[i] && n + 1 < cap) {
		if (s[i] == '&') {
			if (!strncmp(s + i, "&quot;", 6)) {
				d[n++] = '"'; i += 6; continue;
			}
			if (!strncmp(s + i, "&#39;", 5)) {
				d[n++] = '\''; i += 5; continue;
			}
			if (!strncmp(s + i, "&amp;", 5)) {
				d[n++] = '&'; i += 5; continue;
			}
			if (!strncmp(s + i, "&lt;", 4)) {
				d[n++] = '<'; i += 4; continue;
			}
			if (!strncmp(s + i, "&gt;", 4)) {
				d[n++] = '>'; i += 4; continue;
			}
		}
		d[n++] = s[i++];
	}
	d[n] = '\0';
}

/* el.onclick = fn / window.onload = fn: an event handler IDL property.
 * Elements whose on<event> attribute is set use the attribute instead. */
static void run_prop_handler(js_State *state, unsigned int target,
			     const char *type, int slot, int *prevented)
{
	char name[40];

	if (!events[slot].objref[0])
		return;
	snprintf(name, sizeof(name), "on%s", type);
	if (D && target < D->nnode && br_find_attr(D, target, name))
		return;
	push_event_target(state, target);
	js_getproperty(state, -1, name);
	if (!js_iscallable(state, -1)) {
		js_pop(state, 2);
		return;
	}
	js_rot2(state);
	js_getregistry(state, events[slot].objref);
	if (js_pcall(state, 1)) {
		report_top(state);
		return;
	}
	if (js_isboolean(state, -1) && !js_toboolean(state, -1) && prevented)
		*prevented = 1;
	js_pop(state, 1);
}

/* Inline on<event> attributes run at the target and while bubbling, after
 * the registered listeners for that node.  The handler gets the event and
 * the element as `this`; a false return prevents the default action. */
static void run_inline_handler(js_State *state, unsigned int node,
			       const char *type, int slot, int *prevented)
{
	char name[40], body[512], src[640];
	const char *attr;
	int truthy;

	if (!D || node >= D->nnode || !events[slot].objref[0])
		return;
	snprintf(name, sizeof(name), "on%s", type);
	attr = br_find_attr(D, node, name);
	if (!attr || !attr[0])
		return;
	inline_attr_decode(attr, body, sizeof(body));
	snprintf(src, sizeof(src), "(function(event){ %s\n})", body);
	if (js_try(state)) {
		/* The throw already unwound this try frame. */
		js_pop(state, 1);
		return;
	}
	js_loadstring(state, "[inline]", src);
	/* The script evaluates the function expression; run it first, then
	 * call the resulting function with the element as `this`. */
	js_pushundefined(state);
	if (js_pcall(state, 0) || !js_iscallable(state, -1)) {
		js_pop(state, 1);
		js_endtry(state);
		return;
	}
	push_node(state, node + 1);
	js_getregistry(state, events[slot].objref);
	if (js_pcall(state, 1)) {
		js_pop(state, 1);
		js_endtry(state);
		return;
	}
	truthy = js_toboolean(state, -1);
	js_pop(state, 1);
	js_endtry(state);
	if (!truthy && prevented)
		*prevented = 1;
}

static int dispatch_object(js_State *state, unsigned int target,
			   int supplied_idx, const char *fallback,
			   int def_bubbles, int def_cancelable)
{
	unsigned int path[64];
	char type[32];
	int np = 0, slot, i, prevented;

	if (supplied_idx)
		js_copy(state, supplied_idx);
	else
		js_newobject(state);
	slot = event_prepare(state, target);
	if (slot < 0) {
		js_pushboolean(state, 1);
		return 1;
	}
	ev_get_string(state, slot, "type", type, sizeof(type), fallback);
	if (!type[0]) {
		js_unref(state, events[slot].objref);
		events[slot].objref[0] = '\0';
		events[slot].used = 0;
		js_pushboolean(state, 1);
		return 1;
	}
	ev_set_string(state, slot, "type", type);
	ev_set_bool(state, slot, "bubbles",
		    ev_get_bool(state, slot, "bubbles", def_bubbles));
	ev_set_bool(state, slot, "cancelable",
		    ev_get_bool(state, slot, "cancelable", def_cancelable));

	path[np++] = target;
	if (target != JS_TARGET_WINDOW && target != JS_TARGET_DOCUMENT &&
	    D && target < D->nnode) {
		unsigned int cur = target;
		int p;

		while ((p = node_parent_idx(cur)) >= 0 &&
		       np < (int)(sizeof(path) / sizeof(path[0]))) {
			path[np++] = (unsigned int)p;
			cur = (unsigned int)p;
		}
	}
	if (target != JS_TARGET_WINDOW)
		path[np++] = JS_TARGET_DOCUMENT;
	if (target != JS_TARGET_WINDOW &&
	    np < (int)(sizeof(path) / sizeof(path[0])))
		path[np++] = JS_TARGET_WINDOW;

	/* Capture from the outermost ancestor down to the parent. */
	for (i = np - 1; i > 0; i--) {
		if (events[slot].stopped)
			break;
		listener_phase(state, path[i], type, 1, slot);
	}
	/* Target phase: capture and bubble listeners in registration order. */
	if (!events[slot].stopped) {
		listener_phase(state, path[0], type, 0, slot);
		if (!events[slot].stopped)
			run_inline_handler(state, path[0], type, slot,
					   &events[slot].prevented);
		if (!events[slot].stopped)
			run_prop_handler(state, path[0], type, slot,
					 &events[slot].prevented);
	}
	/* Bubble only for events that ask for it; stopPropagation stops the
	 * remaining ancestors. */
	if (ev_get_bool(state, slot, "bubbles", def_bubbles)) {
		for (i = 1; i < np && !events[slot].stopped; i++) {
			listener_phase(state, path[i], type, 2, slot);
			if (!events[slot].stopped &&
			    path[i] != JS_TARGET_WINDOW &&
			    path[i] != JS_TARGET_DOCUMENT)
				run_inline_handler(state, path[i], type, slot,
						   &events[slot].prevented);
			if (!events[slot].stopped)
				run_prop_handler(state, path[i], type, slot,
						 &events[slot].prevented);
		}
	}

	prevented = events[slot].prevented;
	js_unref(state, events[slot].objref);
	events[slot].objref[0] = '\0';
	events[slot].used = 0;
	js_pushboolean(state, prevented ? 0 : 1);
	return prevented ? 0 : 1;
}

static void add_listener(js_State *state, unsigned int target, int remove)
{
	const char *type;
	int i;

	int capture = 0, once = 0;

	if (!js_iscallable(state, 2) && !js_isobject(state, 2))
		return;
	type = js_tostring(state, 1);
	if (!type[0])
		return;
	if (js_isobject(state, 3)) {
		js_getproperty(state, 3, "capture");
		capture = js_toboolean(state, -1);
		js_pop(state, 1);
		js_getproperty(state, 3, "once");
		once = js_toboolean(state, -1);
		js_pop(state, 1);
	} else {
		capture = js_toboolean(state, 3);
	}
	if (!remove) {
		/* A second registration of the same callback is a no-op. */
		for (i = 0; i < JS_LISTENERS; i++) {
			struct js_listener *l = &listeners[i];
			int eq;

			if (!l->used || l->target != target ||
			    l->capture != capture || strcmp(l->type, type))
				continue;
			js_getregistry(state, l->ref);
			js_copy(state, 2);
			eq = js_equal(state);
			js_pop(state, 2);
			if (eq)
				return;
		}
		for (i = 0; i < JS_LISTENERS; i++)
			if (!listeners[i].used)
				break;
		if (i == JS_LISTENERS)
			return;
		listeners[i].used = 1;
		listeners[i].once = (unsigned char)once;
		listeners[i].capture = (unsigned char)capture;
		listeners[i].target = target;
		snprintf(listeners[i].type, sizeof(listeners[i].type), "%s",
			 type);
		js_copy(state, 2);
		snprintf(listeners[i].ref, sizeof(listeners[i].ref), "%s",
			 js_ref(state));
		return;
	}
	for (i = 0; i < JS_LISTENERS; i++) {
		struct js_listener *l = &listeners[i];
		int eq;

		if (!l->used || l->target != target ||
		    l->capture != capture || strcmp(l->type, type) != 0)
			continue;
		js_getregistry(state, l->ref);
		js_copy(state, 2);
		eq = js_equal(state);
		js_pop(state, 2);
		if (!eq)
			continue;
		js_unref(state, l->ref);
		l->used = 0;
		return;
	}
}

static void node_addlistener(js_State *state)
{
	unsigned int node = (unsigned int)(uintptr_t)
				js_currentfunctiondata(state) - 1;

	add_listener(state, node, 0);
}

static void node_removelistener(js_State *state)
{
	unsigned int node = (unsigned int)(uintptr_t)
				js_currentfunctiondata(state) - 1;

	add_listener(state, node, 1);
}

/* document.dispatchEvent / window.dispatchEvent (WebComponentsReady, custom
 * app events): the same dispatcher, targeting document or window. */
static void target_dispatchevent(js_State *state, unsigned int target)
{
	if (!D || !js_isobject(state, 1)) {
		js_pushboolean(state, 1);
		return;
	}
	dispatch_object(state, target, 1, "event", 1, 0);
}

static void doc_dispatchevent(js_State *state)
{
	target_dispatchevent(state, JS_TARGET_DOCUMENT);
}

static void win_dispatchevent(js_State *state)
{
	target_dispatchevent(state, JS_TARGET_WINDOW);
}

static void node_dispatchevent(js_State *state)
{
	unsigned int node = (unsigned int)(uintptr_t)
				js_currentfunctiondata(state) - 1;

	if (!D || !node) {
		js_pushboolean(state, 1);
		return;
	}
	if (js_isobject(state, 1)) {
		dispatch_object(state, node, 1, "event", 1, 0);
	} else {
		char type[32];
		const char *s = js_tostring(state, 1);
		unsigned int i = 0;

		while (s[i] && i + 1 < sizeof(type)) {
			type[i] = s[i];
			i++;
		}
		type[i] = '\0';
		dispatch_object(state, node, 0, type, 1, 0);
	}
}

static void win_addlistener(js_State *state)
{
	add_listener(state, JS_TARGET_WINDOW, 0);
}

static void win_removelistener(js_State *state)
{
	add_listener(state, JS_TARGET_WINDOW, 1);
}

static void doc_addlistener(js_State *state)
{
	add_listener(state, JS_TARGET_DOCUMENT, 0);
}

static void doc_removelistener(js_State *state)
{
	add_listener(state, JS_TARGET_DOCUMENT, 1);
}

static void event_init(js_State *state)
{
	int slot = (int)(uintptr_t)js_currentfunctiondata(state);
	const char *type;

	if (slot < 0 || slot >= JS_EVENT_TEMPLATES ||
	    !event_templates[slot].used)
		return;
	type = js_tostring(state, 1);
	js_getregistry(state, event_templates[slot].ref);
	if (!js_isobject(state, -1)) {
		js_pop(state, 1);
		return;
	}
	obj_set_string(state, -1, "type", type);
	obj_set_bool(state, -1, "bubbles", js_toboolean(state, 2));
	obj_set_bool(state, -1, "cancelable", js_toboolean(state, 3));
	js_pop(state, 1);
}

static void event_build_object(js_State *state, const char *type,
			       int bubbles, int cancelable, int with_init)
{
	js_newobject(state);
	js_pushstring(state, type ? type : "");
	js_setproperty(state, -2, "type");
	js_pushboolean(state, bubbles != 0);
	js_setproperty(state, -2, "bubbles");
	js_pushboolean(state, cancelable != 0);
	js_setproperty(state, -2, "cancelable");
	js_pushboolean(state, 0);
	js_setproperty(state, -2, "defaultPrevented");
	if (with_init) {
		int i;

		for (i = 0; i < JS_EVENT_TEMPLATES; i++)
			if (!event_templates[i].used)
				break;
		if (i < JS_EVENT_TEMPLATES) {
			event_templates[i].used = 1;
			snprintf(event_templates[i].ref,
				 sizeof(event_templates[i].ref),
				 "jseventtmpl_%d", i);
			js_copy(state, -1);
			js_setregistry(state, event_templates[i].ref);
			def_func_data(state, "initEvent", event_init, 3,
				      (unsigned int)i);
		}
	}
}

static void event_call(js_State *state)
{
	const char *type = js_isdefined(state, 1) ? js_tostring(state, 1) : "";
	int bubbles = 0, cancelable = 0;

	if (js_isobject(state, 2)) {
		js_getproperty(state, 2, "bubbles");
		bubbles = js_toboolean(state, -1);
		js_pop(state, 1);
		js_getproperty(state, 2, "cancelable");
		cancelable = js_toboolean(state, -1);
		js_pop(state, 1);
	}
	event_build_object(state, type, bubbles, cancelable, 1);
}

static void doc_createevent(js_State *state)
{
	const char *type = js_tostring(state, 1);

	event_build_object(state, type, 0, 0, 1);
}

static void custom_event_call(js_State *state)
{
	event_call(state);
	if (js_isobject(state, 2))
		js_getproperty(state, 2, "detail");
	else
		js_pushnull(state);
	js_setproperty(state, -2, "detail");
}

static void mouse_event_call(js_State *state)
{
	static const struct {
		const char *name;
		int is_number;
	} props[] = {
		{ "clientX", 1 }, { "clientY", 1 }, { "screenX", 1 },
		{ "screenY", 1 }, { "button", 1 }, { "buttons", 1 },
		{ "ctrlKey", 0 }, { "shiftKey", 0 }, { "altKey", 0 },
		{ "metaKey", 0 }
	};
	unsigned int i;

	event_call(state);
	if (!js_isobject(state, 2))
		return;
	for (i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		js_getproperty(state, 2, props[i].name);
		if (props[i].is_number) {
			double v = js_isnumber(state, -1) ?
				js_tonumber(state, -1) : 0;

			js_pop(state, 1);
			js_pushnumber(state, v);
		} else {
			int v = js_toboolean(state, -1);

			js_pop(state, 1);
			js_pushboolean(state, v);
		}
		js_setproperty(state, -2, props[i].name);
	}
}

int js_browser_event(unsigned int node, const char *type, int bubbles,
		     int cancelable)
{
	int slot, rv;

	if (!J || !D)
		return 1;
	for (slot = 0; slot < JS_EVENT_SLOTS; slot++)
		if (!events[slot].used)
			break;
	if (slot == JS_EVENT_SLOTS)
		return 1;
	js_setlimit(J, JS_RUN_LIMIT, 0);
	rv = dispatch_object(J, node, 0, type, bubbles, cancelable);
	js_pop(J, 1);
	js_runjobs(J);
	return rv;
}

int js_browser_mouse_event(unsigned int node, const char *type,
			   int bubbles, int related, int x, int y)
{
	int slot, rv;

	if (!J || !D)
		return 1;
	for (slot = 0; slot < JS_EVENT_SLOTS; slot++)
		if (!events[slot].used)
			break;
	if (slot == JS_EVENT_SLOTS)
		return 1;
	js_setlimit(J, JS_RUN_LIMIT, 0);
	js_newobject(J);
	js_pushnumber(J, x); js_setproperty(J, -2, "clientX");
	js_pushnumber(J, y); js_setproperty(J, -2, "clientY");
	js_pushnumber(J, x); js_setproperty(J, -2, "pageX");
	js_pushnumber(J, y); js_setproperty(J, -2, "pageY");
	js_pushnumber(J, x); js_setproperty(J, -2, "screenX");
	js_pushnumber(J, y); js_setproperty(J, -2, "screenY");
	js_pushnumber(J, 0); js_setproperty(J, -2, "button");
	js_pushnumber(J, 0); js_setproperty(J, -2, "buttons");
	js_pushnumber(J, 0); js_setproperty(J, -2, "which");
	if (related >= 0)
		push_node(J, (unsigned int)related + 1);
	else
		js_pushnull(J);
	js_setproperty(J, -2, "relatedTarget");
	/* -1: the object on top (index 0 would mean "none supplied"). */
	rv = dispatch_object(J, node, -1, type, bubbles, 1);
	js_pop(J, 2);
	js_runjobs(J);
	return rv;
}

static unsigned int node_type_value(unsigned int node)
{
	struct br_node *n;

	if (!D || node >= D->nnode)
		return 0;
	n = &D->nodes[node];
	if (n->type == BR_NODE_TEXT)
		return 3;
	if (n->type == BR_NODE_COMMENT)
		return 8;
	if (n->type == BR_NODE_FRAGMENT)
		return 11;
	return 1;
}

static void push_child_list(js_State *state, unsigned int node, int elements)
{
	struct br_node *n;
	unsigned int c, i = 0;

	js_newarray(state);
	if (!D || node >= D->nnode)
		return;
	n = &D->nodes[node];
	for (c = n->first; c; c = D->nodes[c].next) {
		if (elements && D->nodes[c].type != BR_NODE_ELEM)
			continue;
		push_node(state, c + 1);
		js_setindex(state, -2, (int)i++);
	}
}

/* The parent element index of an attached node, or -1 when it has none
 * (a detached subtree root, or a child of the document).  A parent field of
 * 0 is ambiguous: node 0 is the tree root, which is the <html> element itself
 * when the page starts with one, and detached roots also keep parent 0. */
static int node_parent_idx(unsigned int node)
{
	const struct br_node *n;

	if (!D || node >= D->nnode)
		return -1;
	n = &D->nodes[node];
	if (n->parent)
		return n->parent;
	if (node == 0 || (n->flags & BR_NODE_DETACHED))
		return -1;
	return D->nodes[0].type == BR_NODE_ELEM &&
	       D->nodes[0].tag == BR_TAG_HTML ? 0 : -1;
}

static unsigned int node_prev_sibling(unsigned int node)
{
	unsigned int p, c, prev = 0;

	if (!D || node >= D->nnode)
		return 0;
	p = D->nodes[node].parent;
	for (c = D->nodes[p].first; c && c != node; c = D->nodes[c].next)
		prev = c;
	return prev;
}

/* ---- inline style and dataset objects ---- */

static int ci_eq_n(const char *a, const char *b, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		char ca = a[i], cb = b[i];

		if (ca >= 'A' && ca <= 'Z')
			ca = (char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (char)(cb - 'A' + 'a');
		if (ca != cb)
			return 0;
	}
	return 1;
}

/* camelCase JS property -> CSS property ("marginTop" -> "margin-top"). */
static void css_name(const char *name, char *out, unsigned int cap)
{
	unsigned int n = 0, i;

	if (!strcmp(name, "cssFloat")) {
		if (cap > 6)
			memcpy(out, "float", 6);
		else if (cap)
			out[0] = '\0';
		return;
	}
	for (i = 0; name[i] && n + 2 < cap; i++) {
		char c = name[i];

		if (c >= 'A' && c <= 'Z') {
			if (n == 0 || out[n - 1] != '-')
				out[n++] = '-';
			out[n++] = (char)(c - 'A' + 'a');
		} else {
			out[n++] = c;
		}
	}
	if (cap)
		out[n] = '\0';
}

/* camelCase dataset property -> attribute name ("fooBar" -> "data-foo-bar"). */
static void data_name(const char *name, char *out, unsigned int cap)
{
	unsigned int n = 0, i;

	for (i = 0; i < 5 && n + 1 < cap; i++)
		out[n++] = "data-"[i];
	for (i = 0; name[i] && n + 2 < cap; i++) {
		char c = name[i];

		if (c >= 'A' && c <= 'Z') {
			out[n++] = '-';
			c = (char)(c - 'A' + 'a');
		}
		out[n++] = c;
	}
	if (cap)
		out[n] = '\0';
}

static int style_lookup(const char *style, const char *prop, char *out,
			unsigned int cap)
{
	unsigned int i = 0, nl = (unsigned int)strlen(prop);

	while (style && style[i]) {
		unsigned int ns, ne, vs, ve, a, b, k;

		while (style[i] == ' ' || style[i] == ';' || style[i] == '\t')
			i++;
		if (!style[i])
			break;
		ns = i;
		while (style[i] && style[i] != ':' && style[i] != ';')
			i++;
		ne = i;
		if (style[i] != ':') {
			if (style[i] == ';')
				i++;
			continue;
		}
		i++;
		while (style[i] == ' ' || style[i] == '\t')
			i++;
		vs = i;
		while (style[i] && style[i] != ';')
			i++;
		ve = i;
		a = ns;
		b = ne;
		while (a < b && (style[a] == ' ' || style[a] == '\t'))
			a++;
		while (b > a && (style[b - 1] == ' ' || style[b - 1] == '\t'))
			b--;
		while (ve > vs && (style[ve - 1] == ' ' || style[ve - 1] == '\t'))
			ve--;
		if (b - a == nl && ci_eq_n(style + a, prop, nl)) {
			for (k = 0; k < ve - vs && k + 1 < cap; k++)
				out[k] = style[vs + k];
			out[k < cap ? k : cap - 1] = '\0';
			return 1;
		}
	}
	return 0;
}

static unsigned int style_count(const char *style)
{
	unsigned int i = 0, n = 0;

	while (style && style[i]) {
		while (style[i] == ' ' || style[i] == ';' || style[i] == '\t')
			i++;
		if (!style[i])
			break;
		while (style[i] && style[i] != ';')
			i++;
		n++;
	}
	return n;
}

static unsigned int style_span(const char *style, unsigned int i)
{
	while (style[i] == ' ' || style[i] == ';' || style[i] == '\t')
		i++;
	return i;
}

/* Properties whose change only repaints the affected box; none of them
 * changes layout.  transform also only paints (the engine applies
 * translate/scale/rotate at paint time), but its box may move outside the
 * old layout rectangle, so the host repaints the page for it. */
static int style_paint_flags(const char *prop)
{
	static const char *const paint[] = {
		"opacity", "color", "visibility", "background",
		"background-color", "background-image", "background-position",
		"background-size", "background-repeat", "border-color",
		"border-top-color", "border-right-color",
		"border-bottom-color", "border-left-color"
	};
	unsigned int i;

	for (i = 0; i < sizeof(paint) / sizeof(paint[0]); i++)
		if (!strcmp(prop, paint[i]))
			return (i >= 3 && i <= 8) ? 1 : 0;
	if (!strcmp(prop, "transform") || !strcmp(prop, "transform-origin"))
		return 2;
	return -1;
}

static void style_notify_host(unsigned int node, const char *prop)
{
	int flags = style_paint_flags(prop);

	if (flags >= 0 && host.paint_changed) {
		host.paint_changed(node, flags);
		return;
	}
	if (host.changed)
		host.changed();
}

static void style_update(unsigned int node, const char *prop,
			 const char *value, int remove)
{
	const char *old = br_find_attr(D, node, "style");
	char arr[512];
	unsigned int n = 0, i = 0, nl = (unsigned int)strlen(prop);
	int replaced = 0;

	if (remove && !old)
		return;
	while (old && old[i] && n + 2 < sizeof(arr)) {
		unsigned int start = style_span(old, i);
		unsigned int ns, ne, ve, a, b, k;

		i = start;
		if (!old[i])
			break;
		ns = i;
		while (old[i] && old[i] != ':' && old[i] != ';')
			i++;
		ne = i;
		if (old[i] == ':') {
			i++;
			while (old[i] == ' ' || old[i] == '\t')
				i++;
			while (old[i] && old[i] != ';')
				i++;
		}
		ve = i;
		a = ns;
		b = ne;
		while (a < b && (old[a] == ' ' || old[a] == '\t'))
			a++;
		while (b > a && (old[b - 1] == ' ' || old[b - 1] == '\t'))
			b--;
		if (b - a == nl && ci_eq_n(old + a, prop, nl)) {
			replaced = 1;
			/* Drop the old declaration whether it is removed or
			 * replaced; a replacement is appended once below. */
			continue;
		}
		for (k = ns; k < ve && n + 1 < sizeof(arr); k++)
			arr[n++] = old[k];
		if (n + 1 < sizeof(arr))
			arr[n++] = ';';
	}
	if (replaced && (remove || !value || !value[0])) {
		arr[n] = '\0';
		br_set_attr(D, node, "style", arr, n);
		br_runtime_style_changed(D, node);
		style_notify_host(node, prop);
		return;
	}
	if (value && value[0] && n + nl + strlen(value) + 3 < sizeof(arr)) {
		for (i = 0; i < nl; i++)
			arr[n++] = prop[i];
		arr[n++] = ':';
		for (i = 0; value[i]; i++)
			arr[n++] = value[i];
		arr[n++] = ';';
	}
	arr[n] = '\0';
	br_set_attr(D, node, "style", arr, n);
	br_runtime_style_changed(D, node);
	style_notify_host(node, prop);
}

static void style_getproperty(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	char val[256];

	if (style_lookup(br_find_attr(D, node, "style"),
			 js_tostring(state, 1), val, sizeof(val)))
		js_pushstring(state, val);
	else
		js_pushstring(state, "");
}

static void style_setproperty(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	style_update(node, js_tostring(state, 1),
		     js_tostring(state, 2), 0);
}

static void style_removeproperty(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *prop = js_tostring(state, 1);
	char old[256];
	int had = style_lookup(br_find_attr(D, node, "style"), prop,
			       old, sizeof(old));

	style_update(node, prop, "", 1);
	if (had)
		js_pushstring(state, old);
	else
		js_pushstring(state, "");
}

static int style_has(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	const char *style;
	char prop[64], val[256];

	if (!D || node >= D->nnode)
		return 0;
	style = br_find_attr(D, node, "style");
	if (!strcmp(name, "cssText")) {
		js_pushstring(state, style ? style : "");
		return 1;
	}
	if (!strcmp(name, "length")) {
		js_pushnumber(state, style_count(style));
		return 1;
	}
	if (!strcmp(name, "getPropertyValue")) {
		push_func_data(state, name, style_getproperty, 1, node + 1);
		return 1;
	}
	if (!strcmp(name, "setProperty")) {
		push_func_data(state, name, style_setproperty, 2, node + 1);
		return 1;
	}
	if (!strcmp(name, "removeProperty")) {
		push_func_data(state, name, style_removeproperty, 1, node + 1);
		return 1;
	}
	css_name(name, prop, sizeof(prop));
	if (style_lookup(style, prop, val, sizeof(val)))
		js_pushstring(state, val);
	else
		js_pushstring(state, "");
	return 1;
}

static int style_put(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	const char *value;
	char prop[64];

	if (!D || node >= D->nnode)
		return 0;
	value = js_tostring(state, -1);
	if (!strcmp(name, "cssText")) {
		br_set_attr(D, node, "style", value, (unsigned int)strlen(value));
		br_runtime_style_changed(D, node);
		if (host.changed)
			host.changed();
		return 1;
	}
	css_name(name, prop, sizeof(prop));
	style_update(node, prop, value, 0);
	return 1;
}

static void push_style_object(js_State *state, unsigned int node)
{
	char key[32];

	snprintf(key, sizeof(key), "sty_%u", node + 1);
	js_getregistry(state, key);
	if (!js_isundefined(state, -1))
		return;
	js_pop(state, 1);
	js_getregistry(state, "wrapproto");
	js_newuserdatax(state, "style", (void *)(uintptr_t)(node + 1),
			style_has, style_put, 0, 0);
	js_copy(state, -1);
	js_setregistry(state, key);
}

static int dataset_has(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	char attr[64];
	const char *value;

	if (!D || node >= D->nnode)
		return 0;
	data_name(name, attr, sizeof(attr));
	value = br_find_attr(D, node, attr);
	/* A missing data-* attribute is not a property: answering with
	 * undefined made `"x" in el.dataset` true for every name, and
	 * google.com's click handler, which looks for the nearest element
	 * with `"cthref" in dataset`, navigated every click to "null". */
	if (!value)
		return 0;
	js_pushstring(state, value);
	return 1;
}

static int dataset_put(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	char attr[64];
	const char *value = js_tostring(state, -1);

	if (!D || node >= D->nnode)
		return 0;
	data_name(name, attr, sizeof(attr));
	br_set_attr(D, node, attr, value, (unsigned int)strlen(value));
	if (host.changed)
		host.changed();
	return 1;
}

static int dataset_delete(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	char attr[64];

	(void)state;
	if (!D || node >= D->nnode)
		return 0;
	data_name(name, attr, sizeof(attr));
	br_remove_attr(D, node, attr);
	if (host.changed)
		host.changed();
	return 1;
}

static void push_dataset(js_State *state, unsigned int node)
{
	char key[32];

	snprintf(key, sizeof(key), "ds_%u", node + 1);
	js_getregistry(state, key);
	if (!js_isundefined(state, -1))
		return;
	js_pop(state, 1);
	js_getregistry(state, "wrapproto");
	js_newuserdatax(state, "dataset", (void *)(uintptr_t)(node + 1),
			dataset_has, dataset_put, dataset_delete, 0);
	js_copy(state, -1);
	js_setregistry(state, key);
}

static void node_class_set(unsigned int node, const char *classes)
{
	br_set_attr(D, node, "class", classes,
		    (unsigned int)strlen(classes));
	if (host.changed)
		host.changed();
}

static int class_has(const char *classes, const char *name)
{
	unsigned int i = 0;

	if (!classes)
		return 0;
	while (classes[i]) {
		unsigned int start;

		while (classes[i] == ' ' || classes[i] == '\t')
			i++;
		start = i;
		while (classes[i] && classes[i] != ' ' && classes[i] != '\t')
			i++;
		if (i - start == strlen(name) &&
		    !strncmp(classes + start, name, i - start))
			return 1;
	}
	return 0;
}

static void class_add(unsigned int node, const char *name, int add)
{
	const char *old = node_attr(node, "class");
	char buf[2048];                 /* BR_CLASS_MAX: Tailwind class lists */
	unsigned int n = 0, i = 0;

	if (add) {
		if (class_has(old, name))
			return;
		if (old && old[0]) {
			while (old[i] && n + 1 < sizeof(buf))
				buf[n++] = old[i++];
			if (n + 1 < sizeof(buf))
				buf[n++] = ' ';
		}
		i = 0;
		while (name[i] && n + 1 < sizeof(buf))
			buf[n++] = name[i++];
	} else {
		if (!old)
			return;
		while (old[i]) {
			unsigned int start;

			while (old[i] == ' ' || old[i] == '\t')
				i++;
			start = i;
			while (old[i] && old[i] != ' ' && old[i] != '\t')
				i++;
			if (i - start == strlen(name) &&
			    !strncmp(old + start, name, i - start))
				continue;
			if (n && n + 1 < sizeof(buf))
				buf[n++] = ' ';
			{
				unsigned int k;

				for (k = start; k < i && n + 1 < sizeof(buf);
				     k++)
					buf[n++] = old[k];
			}
		}
	}
	buf[n] = '\0';
	node_class_set(node, buf);
}

static void node_classlist_add(js_State *state)
{
	class_add(node_of(js_currentfunctiondata(state)),
		  js_tostring(state, 1), 1);
}

static void node_classlist_remove(js_State *state)
{
	class_add(node_of(js_currentfunctiondata(state)),
		  js_tostring(state, 1), 0);
}

static void node_classlist_toggle(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *name = js_tostring(state, 1);
	int has = class_has(node_attr(node, "class"), name);
	int want = !has;

	if (js_isdefined(state, 2))
		want = js_toboolean(state, 2);
	if (want != has)
		class_add(node, name, want);
	js_pushboolean(state, want);
}

static void node_classlist_contains(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	js_pushboolean(state, class_has(node_attr(node, "class"),
					js_tostring(state, 1)));
}

static unsigned int class_count(const char *classes)
{
	unsigned int i = 0, n = 0;

	if (!classes)
		return 0;
	while (classes[i]) {
		while (classes[i] == ' ' || classes[i] == '\t')
			i++;
		if (!classes[i])
			break;
		n++;
		while (classes[i] && classes[i] != ' ' && classes[i] != '\t')
			i++;
	}
	return n;
}

/* ---- innerHTML / outerHTML serialization ---- */

#define JS_SERIALIZE_MAX (2u * 1024u * 1024u)

struct sbuf {
	char *p;
	unsigned int n, cap;
	int full;
};

static void sb_put(struct sbuf *b, const char *s, unsigned int len)
{
	if (b->full)
		return;
	if (b->n + len + 1 > b->cap) {
		unsigned int nc = b->cap ? b->cap : 1024;
		char *np;

		while (nc < b->n + len + 1)
			nc *= 2;
		if (nc > JS_SERIALIZE_MAX) {
			b->full = 1;
			return;
		}
		np = (char *)realloc(b->p, nc);
		if (!np) {
			b->full = 1;
			return;
		}
		b->p = np;
		b->cap = nc;
	}
	memcpy(b->p + b->n, s, len);
	b->n += len;
	b->p[b->n] = '\0';
}

static void sb_str(struct sbuf *b, const char *s)
{
	sb_put(b, s, (unsigned int)strlen(s));
}

static void sb_escaped(struct sbuf *b, const char *s, unsigned int len,
		       int attr)
{
	unsigned int i, start = 0;

	for (i = 0; i < len; i++) {
		const char *rep = 0;

		if (s[i] == '&')
			rep = "&amp;";
		else if (s[i] == '<' && !attr)
			rep = "&lt;";
		else if (s[i] == '>' && !attr)
			rep = "&gt;";
		else if (s[i] == '"' && attr)
			rep = "&quot;";
		else if ((unsigned char)s[i] == 0xA0)
			rep = "&nbsp;";
		if (!rep)
			continue;
		sb_put(b, s + start, i - start);
		sb_str(b, rep);
		start = i + 1;
	}
	sb_put(b, s + start, len - start);
}

static void serialize_node(struct sbuf *b, unsigned int node, int depth);

static void serialize_children(struct sbuf *b, unsigned int node, int depth)
{
	unsigned int c;

	for (c = D->nodes[node].first; c && !b->full; c = D->nodes[c].next)
		serialize_node(b, c, depth + 1);
}

/* HTML serialization of the parsed tree (lower-case names, quoted
 * attributes, raw text inside script/style, no end tag for void
 * elements).  heise reads its JSON config through innerHTML; DOMPurify
 * returns its result the same way. */
static void serialize_node(struct sbuf *b, unsigned int node, int depth)
{
	struct br_node *n;
	char name[64];
	unsigned int i;
	const char *p, *end;

	if (!D || node >= D->nnode || depth > 200 || b->full)
		return;
	n = &D->nodes[node];
	if (n->type == BR_NODE_TEXT) {
		unsigned int par = n->parent;
		int raw = par < D->nnode &&
			  D->nodes[par].type == BR_NODE_ELEM &&
			  (D->nodes[par].tag == BR_TAG_SCRIPT ||
			   D->nodes[par].tag == BR_TAG_STYLE ||
			   D->nodes[par].tag == BR_TAG_NOSCRIPT);

		if (raw)
			sb_put(b, D->text + n->text_off, n->text_len);
		else
			sb_escaped(b, D->text + n->text_off, n->text_len, 0);
		return;
	}
	if (n->type == BR_NODE_COMMENT) {
		sb_str(b, "<!--");
		sb_put(b, D->text + n->text_off, n->text_len);
		sb_str(b, "-->");
		return;
	}
	if (n->type == BR_NODE_FRAGMENT) {
		serialize_children(b, node, depth);
		return;
	}
	node_name(node, name, sizeof(name));
	for (i = 0; name[i]; i++)
		if (name[i] >= 'A' && name[i] <= 'Z')
			name[i] = (char)(name[i] - 'A' + 'a');
	sb_str(b, "<");
	sb_str(b, name);
	p = D->attrs + n->extra_off;
	end = p + n->extra_len;
	while (n->extra_len && p + 1 < end) {
		const char *an = p, *av;

		p += strlen(p) + 1;
		if (p >= end)
			break;
		av = p;
		p += strlen(p) + 1;
		sb_str(b, " ");
		sb_str(b, an);
		sb_str(b, "=\"");
		sb_escaped(b, av, (unsigned int)strlen(av), 1);
		sb_str(b, "\"");
	}
	sb_str(b, ">");
	if (br_tag_is_void(n->tag) && !n->first)
		return;
	serialize_children(b, node, depth);
	sb_str(b, "</");
	sb_str(b, name);
	sb_str(b, ">");
}

static void push_serialized(js_State *state, unsigned int node, int outer)
{
	struct sbuf b;

	memset(&b, 0, sizeof(b));
	if (outer)
		serialize_node(&b, node, 0);
	else
		serialize_children(&b, node, 0);
	js_pushlstring(state, b.p ? b.p : "", (int)b.n);
	free(b.p);
}

static void push_attributes(js_State *state, unsigned int node)
{
	struct br_node *n;
	const char *p, *end;
	unsigned int count = 0;

	/* An array, so [...el.attributes] and for-of work (GitHub). */
	js_newarray(state);
	if (!D || node >= D->nnode)
		return;
	n = &D->nodes[node];
	p = D->attrs + n->extra_off;
	end = p + n->extra_len;
	while (p + 1 < end) {
		const char *an = p;
		const char *av;

		p += strlen(p) + 1;
		if (p >= end)
			break;
		av = p;
		p += strlen(p) + 1;
		js_newobject(state);
		js_pushstring(state, an);
		js_setproperty(state, -2, "name");
		js_pushstring(state, av);
		js_setproperty(state, -2, "value");
		js_pushboolean(state, 1);
		js_setproperty(state, -2, "specified");
		/* Array-like: attributes[i] and attributes[name] both work. */
		js_copy(state, -1);
		js_setproperty(state, -3, an);
		js_setindex(state, -2, (int)count);
		count++;
	}
	js_pushnumber(state, count);
	js_setproperty(state, -2, "length");
}

static void push_classlist(js_State *state, unsigned int node)
{
	/* The prelude's live DOMTokenList (item/[i]/replace/forEach/...); the
	 * C object below is the fallback before the prelude ran. */
	js_getglobal(state, "__nb_tokens");
	if (js_iscallable(state, -1)) {
		js_pushundefined(state);
		push_node(state, node + 1);
		js_pushstring(state, "class");
		if (!js_pcall(state, 2))
			return;
	}
	js_pop(state, 1);
	js_newobject(state);
	def_func_data(state, "add", node_classlist_add, 1, node + 1);
	def_func_data(state, "remove", node_classlist_remove, 1, node + 1);
	def_func_data(state, "toggle", node_classlist_toggle, 1, node + 1);
	def_func_data(state, "contains", node_classlist_contains, 1, node + 1);
	js_pushnumber(state, class_count(node_attr(node, "class")));
	js_setproperty(state, -2, "length");
}

static void node_getattr(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	push_attr(state, node, js_tostring(state, 1), 1);
}

static void node_setattr(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *name = js_tostring(state, 1);
	const char *value = js_tostring(state, 2);
	char lower[64];
	unsigned int i;

	for (i = 0; name[i] && i + 1 < sizeof(lower); i++) {
		char c = name[i];
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		lower[i] = c;
	}
	lower[i] = '\0';
	br_set_attr(D, node, lower, value, (unsigned int)strlen(value));
	if (!strcmp(lower, "style"))
		br_runtime_style_changed(D, node);
	if (host.changed)
		host.changed();
}

static void node_removeattr(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *name = js_tostring(state, 1);
	char lower[64];
	unsigned int i;

	for (i = 0; name[i] && i + 1 < sizeof(lower); i++) {
		char c = name[i];
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		lower[i] = c;
	}
	lower[i] = '\0';
	br_remove_attr(D, node, lower);
	if (!strcmp(lower, "style"))
		br_runtime_style_changed(D, node);
	if (host.changed)
		host.changed();
}

static void node_hasattr(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	js_pushboolean(state, node_attr(node, js_tostring(state, 1)) != 0);
}


static void node_appendchild(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int child = arg_node(state, 1);

	int frag = child && child - 1 < D->nnode &&
		   D->nodes[child - 1].type == BR_NODE_FRAGMENT;

	if (br_append_child(D, node, child) != 0) {
		js_pushnull(state);
		return;
	}
	if (host.changed)
		host.changed();
	scripts_inserted(frag ? node + 1 : child);
	if (D->nodes[node].type == BR_NODE_ELEM &&
	    D->nodes[node].tag == BR_TAG_SCRIPT)
		scripts_inserted(node + 1);
	push_node(state, child);
}

static void node_insertbefore(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int child = arg_node(state, 1);
	unsigned int before = 0;

	int frag = child && child - 1 < D->nnode &&
		   D->nodes[child - 1].type == BR_NODE_FRAGMENT;

	if (!js_isnull(state, 2) && !js_isundefined(state, 2))
		before = arg_node(state, 2);
	if (br_insert_before(D, node, child, before) != 0) {
		js_pushnull(state);
		return;
	}
	if (host.changed)
		host.changed();
	scripts_inserted(frag ? node + 1 : child);
	push_node(state, child);
}

static void node_removechild(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int child = arg_node(state, 1);

	if (br_remove_child(D, node, child) != 0) {
		js_pushnull(state);
		return;
	}
	if (host.changed)
		host.changed();
	push_node(state, child);
}

static void node_replacechild(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int child = arg_node(state, 1);
	unsigned int old = arg_node(state, 2);

	br_insert_before(D, node, child, old);
	br_remove_child(D, node, old);
	if (host.changed)
		host.changed();
	scripts_inserted(child);
	push_node(state, old);
}

static void node_clone(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int h = br_clone_node(D, node + 1,
				       js_toboolean(state, 1));

	push_node(state, h);
}

static void node_contains(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int other = arg_node(state, 1);
	unsigned int p = other;

	while (1) {
		if (p == node) {
			js_pushboolean(state, 1);
			return;
		}
		if (p == 0)
			break;
		p = D->nodes[p].parent;
	}
	js_pushboolean(state, 0);
}

static void node_haschildren(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	js_pushboolean(state, node < D->nnode && D->nodes[node].first != 0);
}

static void node_remove(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int parent = node < D->nnode ? D->nodes[node].parent : 0;

	(void)state;
	if (parent)
		br_remove_child(D, parent, node + 1);
	if (host.changed)
		host.changed();
}

static void node_matches(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	js_pushboolean(state, br_matches(D, node + 1,
					 js_tostring(state, 1)));
}

static void node_click(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	if (host.click)
		host.click(node);
	js_pushundefined(state);
}

static void node_scrollintoview(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	int block = 1;          /* start, the default */

	if (js_isboolean(state, 1)) {
		block = js_toboolean(state, 1) ? 1 : 3;
	} else if (js_isobject(state, 1) && !js_isnull(state, 1)) {
		js_getproperty(state, 1, "block");
		if (js_isstring(state, -1)) {
			const char *b = js_tostring(state, -1);

			if (!strcmp(b, "nearest"))
				block = 0;
			else if (!strcmp(b, "center"))
				block = 2;
			else if (!strcmp(b, "end"))
				block = 3;
			else
				block = 1;
		}
		js_pop(state, 1);
	}
	if (host.scroll_into_view)
		host.scroll_into_view(node, block);
	js_pushundefined(state);
}

/* querySelectorAll & co. return every match (a static buffer: pushing a
 * wrapper runs no page script, so nothing can re-enter it). */
static unsigned int query_out[BR_MAX_NODES];

static void push_query_results(js_State *state, unsigned int root,
			       const char *selector)
{
	unsigned int n = br_query_all(D, root, selector, query_out,
				      BR_MAX_NODES);

	js_newarray(state);
	for (unsigned int i = 0; i < n; i++) {
		push_node(state, query_out[i]);
		js_setindex(state, -2, (int)i);
	}
}

static void node_getelementsbytagname(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	push_query_results(state, node + 1, js_tostring(state, 1));
}

static void node_getelementsbyclassname(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *name = js_tostring(state, 1);
	char sel[256];
	unsigned int n = 0, i = 0;
	while (name[i] && n + 2 < sizeof(sel)) {
		while (name[i] == ' ')
			i++;
		if (!name[i])
			break;
		sel[n++] = '.';
		while (name[i] && name[i] != ' ' && n + 1 < sizeof(sel))
			sel[n++] = name[i++];
	}
	sel[n] = '\0';
	push_query_results(state, node + 1, sel);
}

static void node_queryselector(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	unsigned int out[1];
	unsigned int n = br_query_all(D, node + 1, js_tostring(state, 1),
				      out, 1);

	if (n)
		push_node(state, out[0]);
	else
		js_pushnull(state);
}

static void node_queryselectorall(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	push_query_results(state, node + 1, js_tostring(state, 1));
}

static void push_rect_object(js_State *state, int x, int y, int w, int h)
{
	js_newobject(state);
	js_pushnumber(state, x); js_setproperty(state, -2, "x");
	js_pushnumber(state, y); js_setproperty(state, -2, "y");
	js_pushnumber(state, y); js_setproperty(state, -2, "top");
	js_pushnumber(state, x); js_setproperty(state, -2, "left");
	js_pushnumber(state, x + w); js_setproperty(state, -2, "right");
	js_pushnumber(state, y + h); js_setproperty(state, -2, "bottom");
	js_pushnumber(state, w); js_setproperty(state, -2, "width");
	js_pushnumber(state, h); js_setproperty(state, -2, "height");
}

static void node_getrect(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	int x = 0, y = 0, w = 0, h = 0;

	if (host.rect)
		host.rect(node, &x, &y, &w, &h);
	push_rect_object(state, x, y, w, h);
}

/* Element.getClientRects(): one border box for a laid-out element, none for
 * display:none / unrendered nodes.  Focus traps and dialog libraries use
 * `el.getClientRects().length` to test visibility. */
static void node_getrects(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	int x = 0, y = 0, w = 0, h = 0;

	js_newarray(state);
	if (host.rect && host.rect(node, &x, &y, &w, &h)) {
		push_rect_object(state, x, y, w, h);
		js_setindex(state, -2, 0);
	}
}

static void node_noop(js_State *state)
{
	(void)state;
}

static void node_push_text(js_State *state, unsigned int node)
{
	unsigned int cap = D->text_used + 1;
	char *buf;
	unsigned int len;

	if (cap < 32)
		cap = 32;
	buf = (char *)malloc(cap);
	if (!buf) {
		js_pushstring(state, "");
		return;
	}
	len = br_text_content(D, node, buf, cap);
	js_pushlstring(state, buf, (int)len);
	free(buf);
}

static unsigned int node_form_ancestor(unsigned int node)
{
	while (node && node < D->nnode) {
		if (D->nodes[node].type == BR_NODE_ELEM &&
		    D->nodes[node].tag == BR_TAG_FORM)
			return node;
		node = D->nodes[node].parent;
	}
	return 0;
}

static void push_form_elements(js_State *state, unsigned int form)
{
	unsigned int out[128];
	int n = 0, i;

	if (host.form_elements)
		n = host.form_elements(form, out, (int)(sizeof(out) /
						       sizeof(out[0])));
	js_newarray(state);
	for (i = 0; i < n; i++) {
		const char *name;

		push_node(state, out[i] + 1);
		js_setindex(state, -2, i);
		name = br_find_attr(D, out[i], "name");
		if (name && name[0]) {
			push_node(state, out[i] + 1);
			js_setproperty(state, -2, name);
		}
	}
}

static void form_submit_js(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	if (host.form_submit)
		host.form_submit(node);
}

static void form_reset_js(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));

	if (host.form_reset)
		host.form_reset(node);
}

/* Userdata property hooks: every element wrapper carries node + 1. */
static int node_has(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);
	struct br_node *n;
	char buf[64];

	if (!D || node >= D->nnode)
		return 0;
	n = &D->nodes[node];

	if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_FORM) {
		if (!strcmp(name, "elements")) {
			push_form_elements(state, node);
			return 1;
		}
		if (!strcmp(name, "length")) {
			unsigned int out[128];
			int count = 0;

			if (host.form_elements)
				count = host.form_elements(node, out,
					(int)(sizeof(out) / sizeof(out[0])));
			js_pushnumber(state, count);
			return 1;
		}
		if (!strcmp(name, "submit")) {
			push_func_data(state, "submit", form_submit_js, 0,
				       node + 1);
			return 1;
		}
		if (!strcmp(name, "reset")) {
			push_func_data(state, "reset", form_reset_js, 0,
				       node + 1);
			return 1;
		}
	}
	if (!strcmp(name, "form")) {
		unsigned int f;

		if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_FORM)
			f = 0;
		else
			f = node_form_ancestor(node);
		if (f)
			push_node(state, f + 1);
		else
			js_pushnull(state);
		return 1;
	}
	if (!strcmp(name, "textContent") || !strcmp(name, "innerText") ||
	    (!strcmp(name, "text") && n->type == BR_NODE_ELEM &&
	     (n->tag == BR_TAG_SCRIPT || n->tag == BR_TAG_A ||
	      n->tag == BR_TAG_TITLE))) {
		node_push_text(state, node);
		return 1;
	}
	if (!strcmp(name, "nodeValue") ||
	    (!strcmp(name, "data") &&
	     (n->type == BR_NODE_TEXT || n->type == BR_NODE_COMMENT))) {
		if (n->type == BR_NODE_TEXT || n->type == BR_NODE_COMMENT)
			js_pushlstring(state, D->text + n->text_off,
				       (int)n->text_len);
		else
			js_pushnull(state);
		return 1;
	}
	if (!strcmp(name, "nodeType")) {
		js_pushnumber(state, node_type_value(node));
		return 1;
	}
	if (!strcmp(name, "nodeName") || !strcmp(name, "tagName")) {
		node_name(node, buf, sizeof(buf));
		js_pushstring(state, buf);
		return 1;
	}
	if (!strcmp(name, "parentNode") || !strcmp(name, "parentElement")) {
		int p = node_parent_idx(node);

		if (p >= 0)
			push_node(state, (unsigned int)p + 1);
		else if (name[6] == 'N' && !(n->flags & BR_NODE_DETACHED) &&
			 n->type == BR_NODE_ELEM && n->tag == BR_TAG_HTML)
			js_getglobal(state, "document");  /* <html>'s parent */
		else
			js_pushnull(state);
		return 1;
	}
	if (!strcmp(name, "childNodes")) {
		push_child_list(state, node, 0);
		return 1;
	}
	if (!strcmp(name, "children")) {
		push_child_list(state, node, 1);
		return 1;
	}
	if (!strcmp(name, "firstChild")) {
		push_node(state, n->first ? n->first + 1 : 0);
		return 1;
	}
	if (!strcmp(name, "lastChild")) {
		push_node(state, n->last ? n->last + 1 : 0);
		return 1;
	}
	if (!strcmp(name, "firstElementChild") ||
	    !strcmp(name, "lastElementChild")) {
		unsigned int c = n->first;
		unsigned int found = 0;

		if (!strcmp(name, "lastElementChild")) {
			for (c = n->first; c; c = D->nodes[c].next)
				if (D->nodes[c].type == BR_NODE_ELEM)
					found = c;
		} else {
			while (c && D->nodes[c].type != BR_NODE_ELEM)
				c = D->nodes[c].next;
			found = c;
		}
		push_node(state, found ? found + 1 : 0);
		return 1;
	}
	if (!strcmp(name, "nextSibling") || !strcmp(name, "nextElementSibling")) {
		unsigned int c = n->next;
		if (!strcmp(name, "nextElementSibling"))
			while (c && D->nodes[c].type != BR_NODE_ELEM)
				c = D->nodes[c].next;
		push_node(state, c ? c + 1 : 0);
		return 1;
	}
	if (!strcmp(name, "previousSibling") ||
	    !strcmp(name, "previousElementSibling")) {
		unsigned int c = node_prev_sibling(node);
		if (!strcmp(name, "previousElementSibling"))
			while (c && D->nodes[c].type != BR_NODE_ELEM)
				c = node_prev_sibling(c);
		push_node(state, c ? c + 1 : 0);
		return 1;
	}
	if (!strcmp(name, "childElementCount")) {
		unsigned int c, count = 0;
		for (c = n->first; c; c = D->nodes[c].next)
			if (D->nodes[c].type == BR_NODE_ELEM)
				count++;
		js_pushnumber(state, count);
		return 1;
	}
	if (n->tag == BR_TAG_A || n->tag == BR_TAG_AREA) {
		if (!strcmp(name, "href") || !strcmp(name, "protocol") ||
		    !strcmp(name, "host") || !strcmp(name, "hostname") ||
		    !strcmp(name, "port") || !strcmp(name, "pathname") ||
		    !strcmp(name, "search") || !strcmp(name, "hash") ||
		    !strcmp(name, "origin")) {
			push_element_url(state, node, name);
			return 1;
		}
	}
	if (!strcmp(name, "id")) { push_attr(state, node, "id", 0); return 1; }
	if (!strcmp(name, "className")) {
		push_attr(state, node, "class", 0);
		return 1;
	}
	/* Reflected URL attributes are absolute in the DOM (Plausible reads
	 * new URL(document.currentScript.src).origin). */
	if (n->type == BR_NODE_ELEM &&
	    (!strcmp(name, "href") || !strcmp(name, "src") ||
	     (!strcmp(name, "action") && n->tag == BR_TAG_FORM))) {
		push_resolved_attr(state, node, name);
		return 1;
	}
	if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_SELECT) {
		if (!strcmp(name, "options")) {
			push_query_array(state, node + 1, "option");
			return 1;
		}
		if (!strcmp(name, "multiple")) {
			js_pushboolean(state, node_attr(node, "multiple") != 0);
			return 1;
		}
	}
	/* <canvas>: getContext() and friends from the prelude
	 * (__nb_canvas); there is no drawing backend. */
	if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_CANVAS &&
	    (!strcmp(name, "getContext") || !strcmp(name, "toDataURL") ||
	     !strcmp(name, "toBlob") ||
	     !strcmp(name, "transferControlToOffscreen"))) {
		js_getglobal(state, "__nb_canvas");
		js_getproperty(state, -1, name);
		return 1;
	}
	/* HTMLCanvasElement.width/height are reflected unsigned longs with
	 * the 300x150 default (Monaco sizes its minimap canvas this way). */
	if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_CANVAS &&
	    (!strcmp(name, "width") || !strcmp(name, "height"))) {
		const char *a = br_find_attr(D, node, name);
		long v;

		if (a)
			v = strtol(a, NULL, 10);
		else
			v = name[0] == 'w' ? 300 : 150;
		if (v < 0)
			v = 0;
		js_pushnumber(state, (double)v);
		return 1;
	}
	/* <video>/<audio> media elements: the HTMLMediaElement methods come
	 * from the prelude (__nb_media, backed by __nb_media_call), and
	 * <audio> reports its live playback state from browser_audio.c.
	 * <video> stays a placeholder (paused, readyState 0).  The global
	 * object stays below the method on the stack; the hook result is the
	 * top value. */
	if (n->type == BR_NODE_ELEM &&
	    (n->tag == BR_TAG_VIDEO || n->tag == BR_TAG_AUDIO)) {
		if (!strcmp(name, "play") || !strcmp(name, "pause") ||
		    !strcmp(name, "load") || !strcmp(name, "canPlayType")) {
			js_getglobal(state, "__nb_media");
			js_getproperty(state, -1, name);
			return 1;
		}
		if (n->tag == BR_TAG_AUDIO && host.media_state &&
		    (!strcmp(name, "paused") || !strcmp(name, "ended") ||
		     !strcmp(name, "duration") ||
		     !strcmp(name, "currentTime") ||
		     !strcmp(name, "volume") || !strcmp(name, "muted") ||
		     !strcmp(name, "readyState"))) {
			struct js_media_state st;

			memset(&st, 0, sizeof(st));
			st.paused = 1;
			st.volume = 100;
			host.media_state(node, &st);
			if (!strcmp(name, "paused"))
				js_pushboolean(state, st.paused);
			else if (!strcmp(name, "ended"))
				js_pushboolean(state, st.ended);
			else if (!strcmp(name, "duration"))
				js_pushnumber(state, st.dur_ms / 1000.0);
			else if (!strcmp(name, "currentTime"))
				js_pushnumber(state, st.pos_ms / 1000.0);
			else if (!strcmp(name, "volume"))
				js_pushnumber(state, st.volume / 100.0);
			else if (!strcmp(name, "muted"))
				js_pushboolean(state, st.muted);
			else
				js_pushnumber(state, st.ready ? 4 : 0);
			return 1;
		}
		if (!strcmp(name, "paused")) {
			js_pushboolean(state, 1);
			return 1;
		}
		if (!strcmp(name, "readyState")) {
			js_pushnumber(state, 0);
			return 1;
		}
	}
	/* An <option> without a value attribute has its text as value. */
	if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_OPTION &&
	    !strcmp(name, "value") && !node_attr(node, "value")) {
		node_push_text(state, node);
		return 1;
	}
	if (!strcmp(name, "value")) {
		char buf[256];

		if (host.form_value && host.form_value(node, buf, sizeof(buf)))
			js_pushstring(state, buf);
		else
			push_attr(state, node, "value", 0);
		return 1;
	}
	if (!strcmp(name, "type")) { push_attr(state, node, "type", 0); return 1; }
	if (!strcmp(name, "name")) { push_attr(state, node, "name", 0); return 1; }
	if (!strcmp(name, "alt")) { push_attr(state, node, "alt", 0); return 1; }
	if (!strcmp(name, "title")) { push_attr(state, node, "title", 0); return 1; }
	if (!strcmp(name, "checked")) {
		int c = host.form_checked ? host.form_checked(node) : -1;

		js_pushboolean(state, c >= 0 ? c : node_attr(node, name) != 0);
		return 1;
	}
	if (!strcmp(name, "selectedIndex")) {
		int c = host.form_selected ? host.form_selected(node) : -1;

		js_pushnumber(state, c >= 0 ? c : 0);
		return 1;
	}
	if (!strcmp(name, "selected")) {
		int c = host.form_selected ? host.form_selected(node) : -1;

		if (c >= 0)
			js_pushboolean(state, c != 0);
		else
			js_pushboolean(state, node_attr(node, name) != 0);
		return 1;
	}
	if (!strcmp(name, "disabled")) {
		js_pushboolean(state, node_attr(node, name) != 0);
		return 1;
	}
	if (!strcmp(name, "style")) {
		push_style_object(state, node);
		return 1;
	}
	if (!strcmp(name, "dataset") || !strcmp(name, "domStringMap")) {
		push_dataset(state, node);
		return 1;
	}
	if (!strcmp(name, "classList")) {
		push_classlist(state, node);
		return 1;
	}
	if (!strcmp(name, "attributes")) {
		/* The prelude's live NamedNodeMap (React empties an element
		 * with `for (l = el.attributes; l.length;)
		 * el.removeAttributeNode(l[0])`); __nb_rawattrs is the
		 * snapshot it reads. */
		js_getglobal(state, "__nb_attrs");
		if (js_iscallable(state, -1)) {
			js_pushundefined(state);
			push_node(state, node + 1);
			if (!js_pcall(state, 1))
				return 1;
		}
		js_pop(state, 1);
		push_attributes(state, node);
		return 1;
	}
	if (!strcmp(name, "__nb_rawattrs")) {
		push_attributes(state, node);
		return 1;
	}
	if (!strcmp(name, "innerHTML") || !strcmp(name, "outerHTML")) {
		push_serialized(state, node, name[0] == 'o');
		return 1;
	}
	if (!strcmp(name, "ownerDocument")) {
		js_getglobal(state, "document");
		return 1;
	}
	if (!strcmp(name, "localName")) {
		unsigned int i;

		if (n->type != BR_NODE_ELEM) {
			js_pushnull(state);
			return 1;
		}
		node_name(node, buf, sizeof(buf));
		for (i = 0; buf[i]; i++)
			if (buf[i] >= 'A' && buf[i] <= 'Z')
				buf[i] = (char)(buf[i] - 'A' + 'a');
		js_pushstring(state, buf);
		return 1;
	}
	if (!strcmp(name, "namespaceURI")) {
		unsigned int a;

		if (n->type != BR_NODE_ELEM) {
			js_pushnull(state);
			return 1;
		}
		for (a = node; a && a < D->nnode; a = D->nodes[a].parent)
			if (D->nodes[a].type == BR_NODE_ELEM &&
			    D->nodes[a].tag == BR_TAG_SVG)
				break;
		js_pushstring(state, a && a < D->nnode ?
			      "http://www.w3.org/2000/svg" :
			      "http://www.w3.org/1999/xhtml");
		return 1;
	}
	if (!strcmp(name, "isConnected")) {
		/* Connected when the top ancestor hangs off the document root
		 * (index 0); script-created subtrees also have parent 0 but
		 * are not among the root's children. */
		unsigned int a = node, c;
		int conn = node == 0;

		while (a && a < D->nnode && D->nodes[a].parent)
			a = D->nodes[a].parent;
		for (c = D->nodes[0].first; c && !conn; c = D->nodes[c].next)
			if (c == a)
				conn = 1;
		js_pushboolean(state, conn);
		return 1;
	}
	if (!strcmp(name, "relList")) {
		/* Only supports(): Vite's modulepreload polyfill asks it and
		 * otherwise refetches every preloaded module through fetch(). */
		js_newobject(state);
		def_func(state, "supports", rellist_supports, 1);
		return 1;
	}
	if (!strcmp(name, "getAttribute"))
		{ push_func_data(state, "getAttribute", node_getattr, 1, node + 1); return 1; }
	if (!strcmp(name, "setAttribute"))
		{ push_func_data(state, "setAttribute", node_setattr, 2, node + 1); return 1; }
	if (!strcmp(name, "removeAttribute"))
		{ push_func_data(state, "removeAttribute", node_removeattr, 1, node + 1); return 1; }
	if (!strcmp(name, "hasAttribute"))
		{ push_func_data(state, "hasAttribute", node_hasattr, 1, node + 1); return 1; }
	if (!strcmp(name, "appendChild"))
		{ push_func_data(state, "appendChild", node_appendchild, 1, node + 1); return 1; }
	if (!strcmp(name, "insertBefore"))
		{ push_func_data(state, "insertBefore", node_insertbefore, 2, node + 1); return 1; }
	if (!strcmp(name, "removeChild"))
		{ push_func_data(state, "removeChild", node_removechild, 1, node + 1); return 1; }
	if (!strcmp(name, "replaceChild"))
		{ push_func_data(state, "replaceChild", node_replacechild, 2, node + 1); return 1; }
	if (!strcmp(name, "cloneNode"))
		{ push_func_data(state, "cloneNode", node_clone, 1, node + 1); return 1; }
	if (!strcmp(name, "contains"))
		{ push_func_data(state, "contains", node_contains, 1, node + 1); return 1; }
	if (!strcmp(name, "hasChildNodes"))
		{ push_func_data(state, "hasChildNodes", node_haschildren, 0, node + 1); return 1; }
	if (!strcmp(name, "remove"))
		{ push_func_data(state, "remove", node_remove, 0, node + 1); return 1; }
	if (!strcmp(name, "matches") || !strcmp(name, "webkitMatchesSelector") ||
	    !strcmp(name, "mozMatchesSelector") ||
	    !strcmp(name, "msMatchesSelector"))
		{ push_func_data(state, name, node_matches, 1, node + 1); return 1; }
	if (!strcmp(name, "getElementsByTagName"))
		{ push_func_data(state, "getElementsByTagName", node_getelementsbytagname, 1, node + 1); return 1; }
	if (!strcmp(name, "getElementsByClassName"))
		{ push_func_data(state, "getElementsByClassName", node_getelementsbyclassname, 1, node + 1); return 1; }
	if (!strcmp(name, "querySelector"))
		{ push_func_data(state, "querySelector", node_queryselector, 1, node + 1); return 1; }
	if (!strcmp(name, "querySelectorAll"))
		{ push_func_data(state, "querySelectorAll", node_queryselectorall, 1, node + 1); return 1; }
	if (!strcmp(name, "addEventListener"))
		{ push_func_data(state, "addEventListener", node_addlistener, 2, node + 1); return 1; }
	if (!strcmp(name, "removeEventListener"))
		{ push_func_data(state, "removeEventListener", node_removelistener, 2, node + 1); return 1; }
	if (!strcmp(name, "dispatchEvent"))
		{ push_func_data(state, "dispatchEvent", node_dispatchevent, 1, node + 1); return 1; }
	if (!strcmp(name, "getBoundingClientRect"))
		{ push_func_data(state, "getBoundingClientRect", node_getrect, 0, node + 1); return 1; }
	if (!strcmp(name, "getClientRects"))
		{ push_func_data(state, "getClientRects", node_getrects, 0, node + 1); return 1; }
	if (!strcmp(name, "offsetWidth") || !strcmp(name, "offsetHeight") ||
	    !strcmp(name, "clientWidth") || !strcmp(name, "clientHeight") ||
	    !strcmp(name, "scrollWidth") || !strcmp(name, "scrollHeight")) {
		int x = 0, y = 0, w = 0, h = 0;

		/* The root element's client size is the viewport: jQuery's
		 * $(window).height() reads documentElement.clientHeight, and
		 * Bootstrap's tooltip clamps itself to that (0 pushed every
		 * tooltip above the page). */
		if (n->type == BR_NODE_ELEM && n->tag == BR_TAG_HTML &&
		    (!strcmp(name, "clientWidth") ||
		     !strcmp(name, "clientHeight"))) {
			js_pushnumber(state, !strcmp(name, "clientWidth") ?
				      (host.width ? (int)host.width : 1024) :
				      (host.height ? (int)host.height : 768));
			return 1;
		}
		/* Before the first layout an element has no box; a block's
		 * width is then best guessed as the viewport (Vue apps measure
		 * offsetWidth on mount and pick a phone layout for 0).  A
		 * resize event after layout lets them measure again. */
		if (!host.rect || !host.rect(node, &x, &y, &w, &h))
			w = n->type == BR_NODE_ELEM ? (int)host.width : 0;
		js_pushnumber(state, (!strcmp(name, "offsetHeight") ||
				      !strcmp(name, "clientHeight") ||
				      !strcmp(name, "scrollHeight")) ? h : w);
		return 1;
	}
	if (!strcmp(name, "scrollTop") || !strcmp(name, "scrollLeft")) {
		js_pushnumber(state, 0);
		return 1;
	}
	if (!strcmp(name, "click")) {
		push_func_data(state, "click", node_click, 0, node + 1);
		return 1;
	}
	if (!strcmp(name, "scrollIntoView")) {
		push_func_data(state, "scrollIntoView", node_scrollintoview,
			       0, node + 1);
		return 1;
	}
	if (!strcmp(name, "focus") || !strcmp(name, "blur")) {
		push_func_data(state, name, node_noop, 0, node + 1);
		return 1;
	}
	return 0;
}

static void node_set_string(unsigned int node, const char *name,
			    const char *value)
{
	br_set_attr(D, node, name, value, (unsigned int)strlen(value));
	if (!strcmp(name, "style"))
		br_runtime_style_changed(D, node);
	if (host.changed)
		host.changed();
}

static int node_put(js_State *state, void *p, const char *name)
{
	unsigned int node = node_of(p);

	if (!D || node >= D->nnode)
		return 0;
	if (!strcmp(name, "textContent") || !strcmp(name, "innerText") ||
	    (!strcmp(name, "text") && D->nodes[node].type == BR_NODE_ELEM &&
	     (D->nodes[node].tag == BR_TAG_SCRIPT ||
	      D->nodes[node].tag == BR_TAG_A ||
	      D->nodes[node].tag == BR_TAG_TITLE)) ||
	    (!strcmp(name, "innerHTML") &&
	     D->nodes[node].type == BR_NODE_ELEM &&
	     (D->nodes[node].tag == BR_TAG_SCRIPT ||
	      D->nodes[node].tag == BR_TAG_STYLE))) {
		/* script.text, and innerHTML of a raw-text element: the
		 * text is not markup (Google Tag Manager sets inline code
		 * with innerHTML, and `if (-1 < x)` became a tag). */
		const char *text = js_tostring(state, -1);
		unsigned int len = (unsigned int)strlen(text);

		if (br_set_text_content(D, node, text, len) != 0) {
			if (host.status)
				host.status("Page text arena is full", 1);
		} else if (host.changed) {
			host.changed();
		}
		if (D->nodes[node].type == BR_NODE_ELEM &&
		    D->nodes[node].tag == BR_TAG_SCRIPT)
			scripts_inserted(node + 1);
		return 1;
	}
	if (!strcmp(name, "nodeValue") ||
	    (!strcmp(name, "data") &&
	     (D->nodes[node].type == BR_NODE_TEXT ||
	      D->nodes[node].type == BR_NODE_COMMENT))) {
		const char *text = js_tostring(state, -1);

		if (br_set_text_node(D, node, text,
				     (unsigned int)strlen(text)) == 0 &&
		    host.changed)
			host.changed();
		return 1;
	}
	if (node_is_media(node) && host.media_state) {
		if (!strcmp(name, "currentTime")) {
			double s = js_tonumber(state, -1);

			if (!(s > 0))
				s = 0;
			if (host.media_seek)
				host.media_seek(node,
						(unsigned int)(s * 1000.0));
			return 1;
		}
		if (!strcmp(name, "volume")) {
			double v = js_tonumber(state, -1);
			int vol = (int)(v * 100.0 + 0.5);

			if (vol < 0)
				vol = 0;
			if (vol > 100)
				vol = 100;
			if (host.media_volume)
				host.media_volume(node, vol, -1);
			return 1;
		}
		if (!strcmp(name, "muted")) {
			if (host.media_volume)
				host.media_volume(node, -1,
						  js_toboolean(state, -1) ?
						  1 : 0);
			return 1;
		}
	}
	if (D->nodes[node].type == BR_NODE_ELEM &&
	    D->nodes[node].tag == BR_TAG_CANVAS &&
	    (!strcmp(name, "width") || !strcmp(name, "height"))) {
		char b[24];
		long v = (long)js_tointeger(state, -1);

		if (v < 0)
			v = 0;
		if (v > 65535)
			v = 65535;
		snprintf(b, sizeof(b), "%ld", v);
		node_set_string(node, name, b);
		if (host.changed)
			host.changed();
		return 1;
	}
	if (!strcmp(name, "id") || !strcmp(name, "className") ||
	    !strcmp(name, "href") || !strcmp(name, "src") ||
	    !strcmp(name, "value") || !strcmp(name, "type") ||
	    !strcmp(name, "name") || !strcmp(name, "alt") ||
	    !strcmp(name, "title")) {
		const char *value = js_tostring(state, -1);
		if (!strcmp(name, "value") && host.form_set_value &&
		    host.form_set_value(node, value))
			return 1;
		if (!strcmp(name, "className"))
			node_set_string(node, "class", value);
		else
			node_set_string(node, name, value);
		if (!strcmp(name, "src") && node_is_media(node) &&
		    host.media_src_changed)
			host.media_src_changed(node);
		return 1;
	}
	if (!strcmp(name, "selectedIndex")) {
		if (host.form_set_selected)
			host.form_set_selected(node, js_tointeger(state, -1));
		return 1;
	}
	if (!strcmp(name, "checked") || !strcmp(name, "disabled") ||
	    !strcmp(name, "selected")) {
		int b = js_toboolean(state, -1);

		if (!strcmp(name, "checked") && host.form_set_checked &&
		    host.form_set_checked(node, b))
			return 1;
		if (!strcmp(name, "selected") && host.form_set_selected &&
		    host.form_set_selected(node, b ? 1 : 0))
			return 1;
		if (b)
			br_set_attr(D, node, name, "", 0);
		else
			br_remove_attr(D, node, name);
		if (host.changed)
			host.changed();
		return 1;
	}
	if (!strcmp(name, "innerHTML")) {
		const char *html = js_tostring(state, -1);
		char key[32];

		br_set_inner_html(D, node, html, (unsigned int)strlen(html));
		/* Scripts parsed by innerHTML never run (HTML spec). */
		scripts_mark_done(node);
		snprintf(key, sizeof(key), "html_%u", node + 1);
		js_pushstring(state, html);
		js_setregistry(state, key);
		if (host.changed)
			host.changed();
		return 1;
	}
	if (!strcmp(name, "outerHTML")) {
		char key[32];
		snprintf(key, sizeof(key), "html_%u", node + 1);
		js_pushstring(state, js_tostring(state, -1));
		js_setregistry(state, key);
		return 1;
	}
	/* There are no scrollable inner boxes, so an element's scroll offset
	 * stays 0; accept the write (jQuery's scrollTop(0) in Bootstrap's
	 * modal show) instead of letting the getter make it read-only. */
	if (!strcmp(name, "scrollTop") || !strcmp(name, "scrollLeft"))
		return 1;
	if (!strcmp(name, "style")) {
		if (js_isstring(state, -1))
			node_set_string(node, "style",
					js_tostring(state, -1));
		return 1;
	}
	return 0;
}

static int node_delete(js_State *state, void *p, const char *name)
{
	(void)state;
	(void)p;
	(void)name;
	return 0;
}

static void doc_getelementbyid(js_State *state)
{
	const char *id = js_tostring(state, 1);

	push_node(state, br_find_id(D, id));
}

static void console_log(js_State *state)
{
	int i;
	int n = js_gettop(state);

	for (i = 1; i < n; i++) {
		if (i > 1)
			u_putc(' ');
		u_puts(js_tostring(state, i));
	}
	u_putc('\n');
}

static void js_alert(js_State *state)
{
	char msg[160];
	unsigned int used = 0;
	int i;
	int n = js_gettop(state);

	for (i = 1; i < n; i++) {
		const char *s = js_tostring(state, i);
		unsigned int k;

		if (i > 1 && used + 1 < sizeof(msg))
			msg[used++] = ' ';
		for (k = 0; s[k] && used + 1 < sizeof(msg); k++)
			msg[used++] = s[k];
	}
	msg[used] = '\0';
	if (host.status)
		host.status(msg, 0);
}

static void push_query_array(js_State *state, unsigned int root,
			     const char *selector)
{
	push_query_results(state, root, selector);
}

static void doc_create_element(js_State *state)
{
	const char *name = js_tostring(state, 1);
	char lower[64];
	unsigned int i;

	for (i = 0; name[i] && i + 1 < sizeof(lower); i++) {
		char c = name[i];
		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		lower[i] = c;
	}
	lower[i] = '\0';
	push_node(state, br_create_element(D, lower, i));
}

static void doc_create_text(js_State *state)
{
	const char *text = js_tostring(state, 1);
	push_node(state, br_create_text(D, text, (unsigned int)strlen(text)));
}

static void doc_create_comment(js_State *state)
{
	const char *text = js_tostring(state, 1);
	push_node(state, br_create_comment(D, text, (unsigned int)strlen(text)));
}

static void doc_create_fragment(js_State *state)
{
	push_node(state, br_create_fragment(D));
}

static void doc_create_attribute(js_State *state)
{
	const char *name = js_tostring(state, 1);

	js_newobject(state);
	js_pushstring(state, name);
	js_setproperty(state, -2, "name");
	js_pushstring(state, "");
	js_setproperty(state, -2, "value");
	js_pushboolean(state, 1);
	js_setproperty(state, -2, "specified");
}

static void doc_getelementsbytagname(js_State *state)
{
	push_query_array(state, 0, js_tostring(state, 1));
}

static void doc_getelementsbyclassname(js_State *state)
{
	const char *name = js_tostring(state, 1);
	char sel[256];
	unsigned int n = 0, i = 0;

	while (name[i] && n + 2 < sizeof(sel)) {
		while (name[i] == ' ')
			i++;
		if (!name[i])
			break;
		sel[n++] = '.';
		while (name[i] && name[i] != ' ' && n + 1 < sizeof(sel))
			sel[n++] = name[i++];
	}
	sel[n] = '\0';
	push_query_array(state, 0, sel);
}

static void doc_queryselector(js_State *state)
{
	unsigned int out[1];
	unsigned int n = br_query_all(D, 0, js_tostring(state, 1), out, 1);

	if (n)
		push_node(state, out[0]);
	else
		js_pushnull(state);
}

static void doc_queryselectorall(js_State *state)
{
	push_query_array(state, 0, js_tostring(state, 1));
}

/* The page URL as scripts see it: a local page (a bare path) is a file:
 * URL, so `new URL(location.href)` parses (it threw "Invalid URL"). */
static void push_page_href(js_State *state)
{
	const char *u = current_url ? current_url : "";

	if (u[0] == '/') {
		char buf[1040];

		snprintf(buf, sizeof(buf), "file://%s", u);
		js_pushstring(state, buf);
	} else {
		js_pushstring(state, u);
	}
}

static void location_get(js_State *state)
{
	push_page_href(state);
}

/* Length of a URL without its #fragment. */
static unsigned int url_doc_len(const char *u)
{
	unsigned int n = 0;

	while (u[n] && u[n] != '#')
		n++;
	return n;
}

/* Navigate, or, when only the #fragment changes, stay on the page: the
 * host updates the URL (location.href follows it) and a hashchange event is
 * queued.  Hash-routed apps (the Cloudron dashboard) navigate this way; a
 * reload would restart the whole app. */
static void location_go(const char *url)
{
	char abs[1024];
	const char *a;
	unsigned int n;

	if (!current_url || !url) {
		if (host.navigate && url)
			host.navigate(url);
		return;
	}
	/* Local pages are bare paths internally; scripts see file:// URLs. */
	if (current_url[0] == '/' && !strncmp(url, "file://", 7) &&
	    url[7] == '/')
		url += 7;
	url_resolve(current_url, url, abs, sizeof(abs));
	a = abs;
	if (current_url[0] == '/' && !strncmp(a, "file://", 7) && a[7] == '/')
		a += 7;
	n = url_doc_len(a);
	if (host.set_hash && a[n] == '#' && n == url_doc_len(current_url) &&
	    !strncmp(a, current_url, n)) {
		if (strcmp(a, current_url) && host.set_hash(a) == 0)
			hash_pending = 1;
		return;
	}
	if (host.navigate)
		host.navigate(url);
}

static void location_set(js_State *state)
{
	location_go(js_tostring(state, 1));
}

/* assign()/replace(): navigate (the history entry is not replaced yet). */
static void location_assign(js_State *state)
{
	location_go(js_tostring(state, 1));
	js_pushundefined(state);
}

static void location_hash_get(js_State *state)
{
	const char *h = current_url ? strchr(current_url, '#') : 0;

	js_pushstring(state, h && h[1] ? h : "");
}

static void location_hash_set(js_State *state)
{
	const char *v = js_tostring(state, 1);
	char url[1024];
	unsigned int n;

	if (!current_url)
		return;
	n = url_doc_len(current_url);
	if (n + 2 >= sizeof(url))
		return;
	memcpy(url, current_url, n);
	url[n] = '#';
	snprintf(url + n + 1, sizeof(url) - n - 1, "%s", v[0] == '#' ? v + 1 : v);
	location_go(url);
}

static void location_reload(js_State *state)
{
	if (host.navigate && current_url)
		host.navigate(current_url);
	js_pushundefined(state);
}

static void location_tostring(js_State *state)
{
	push_page_href(state);
}

static void win_noop(js_State *state);

struct loc_parts {
	const char *protocol, *host, *hostname, *port, *path, *search, *hash;
	const char *origin;
	unsigned int protocol_len, host_len, hostname_len, port_len;
	unsigned int path_len, search_len, hash_len, origin_len;
};

static void loc_split(const char *u, struct loc_parts *p)
{
	unsigned int n = (unsigned int)strlen(u), i;
	const char *rest;

	memset(p, 0, sizeof(*p));
	p->path = u;
	p->path_len = n;
	p->origin = "null";
	p->origin_len = 4;

	for (i = 0; i < n; i++)
		if (u[i] == ':')
			break;
	if (i + 2 < n && u[i] == ':' && u[i + 1] == '/' && u[i + 2] == '/') {
		const char *hosts = u + i + 3, *hoste = hosts;

		while (*hoste && *hoste != '/' && *hoste != '?' && *hoste != '#')
			hoste++;
		p->protocol = u;
		p->protocol_len = i + 1;
		p->host = hosts;
		p->host_len = (unsigned int)(hoste - hosts);
		p->hostname = hosts;
		p->hostname_len = p->host_len;
		for (i = 0; i < p->hostname_len; i++)
			if (hosts[i] == ':') {
				p->port = hosts + i + 1;
				p->port_len = p->hostname_len - i - 1;
				p->hostname_len = i;
				break;
			}
		p->origin = u;
		p->origin_len = (unsigned int)(hoste - u);
		rest = hoste;
	} else {
		p->protocol = "file:";
		p->protocol_len = 5;
		rest = u;
	}

	{
		const char *q = rest;

		while (*q && *q != '?' && *q != '#')
			q++;
		p->path = rest;
		p->path_len = (unsigned int)(q - rest);
		if (*q == '?') {
			const char *s = q;

			while (*q && *q != '#')
				q++;
			p->search = s;
			p->search_len = (unsigned int)(q - s);
		}
		if (*q == '#') {
			p->hash = q;
			p->hash_len = (unsigned int)strlen(q);
		}
	}
}

/* Dynamic location components: pushState/location changes update
 * current_url in place, so getters always report the live URL. */
static void location_field_get(js_State *state)
{
	int field = (int)(uintptr_t)js_currentfunctiondata(state);
	struct loc_parts p;
	const char *s = "";
	int len = 0;

	loc_split(current_url ? current_url : "", &p);
	switch (field) {
	case 0: s = p.protocol; len = (int)p.protocol_len; break;
	case 1: s = p.host; len = (int)p.host_len; break;
	case 2: s = p.hostname; len = (int)p.hostname_len; break;
	case 3: s = p.port; len = (int)p.port_len; break;
	case 4: s = p.path; len = (int)p.path_len; break;
	case 5: s = p.search; len = (int)p.search_len; break;
	case 6: s = p.origin; len = (int)p.origin_len; break;
	}
	js_pushlstring(state, s ? s : "", len);
}

static void push_location(js_State *state)
{
	static const char *fields[] = {
		"protocol", "host", "hostname", "port", "pathname", "search",
		"origin"
	};
	unsigned int i;

	js_newobject(state);
	js_newcfunction(state, location_get, "get href", 0);
	js_newcfunction(state, location_set, "set href", 1);
	js_defaccessor(state, -3, "href", 0);
	for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		js_newcfunctionx(state, location_field_get, "get", 0,
				 (void *)(uintptr_t)i, 0);
		js_pushundefined(state);
		js_defaccessor(state, -3, fields[i], 0);
	}

	js_newcfunction(state, location_hash_get, "get hash", 0);
	js_newcfunction(state, location_hash_set, "set hash", 1);
	js_defaccessor(state, -3, "hash", 0);
	js_newcfunction(state, location_reload, "reload", 0);
	js_setproperty(state, -2, "reload");
	js_newcfunction(state, location_assign, "assign", 1);
	js_setproperty(state, -2, "assign");
	js_newcfunction(state, location_assign, "replace", 1);
	js_setproperty(state, -2, "replace");
	js_newcfunction(state, location_tostring, "toString", 0);
	js_setproperty(state, -2, "toString");
}

/* ---- URL resolution for <a>/<area> URL properties ---- */

static int url_has_scheme(const char *s)
{
	unsigned int i = 1;

	if (!((s[0] >= 'a' && s[0] <= 'z') ||
	      (s[0] >= 'A' && s[0] <= 'Z')))
		return 0;
	while (s[i]) {
		char c = s[i];

		if (c == ':')
			return 1;
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '+' || c == '-' ||
		      c == '.'))
			return 0;
		i++;
	}
	return 0;
}

static void url_put(char *out, unsigned int cap, unsigned int *n,
		    const char *s, unsigned int len)
{
	unsigned int i;

	for (i = 0; i < len && *n + 1 < cap; i++)
		out[(*n)++] = s[i];
}

/* Collapse //, /./ and /../ inside the path part of an absolute URL. */
static void url_normalize(char *url)
{
	char tmp[1024];
	char *path;
	unsigned int n = 0, i = 0;

	path = strstr(url, "://");
	if (path) {
		path += 3;
		while (*path && *path != '/')
			path++;
	} else {
		path = url;
	}
	if (path[0] != '/')
		return;
	/* The path only: ?query and #fragment are copied verbatim below. */
	while (path[i] && path[i] != '?' && path[i] != '#') {
		unsigned int start;

		while (path[i] == '/')
			i++;
		start = i;
		while (path[i] && path[i] != '/' && path[i] != '?' &&
		       path[i] != '#')
			i++;
		if (i == start)
			continue;
		if (i - start == 1 && path[start] == '.')
			continue;
		if (i - start == 2 && path[start] == '.' &&
		    path[start + 1] == '.') {
			while (n > 0 && tmp[n - 1] != '/')
				n--;
			if (n > 0)
				n--;
			continue;
		}
		if (n + 1 < sizeof(tmp))
			tmp[n++] = '/';
		while (start < i && n + 1 < sizeof(tmp))
			tmp[n++] = path[start++];
	}
	if (n == 0)
		tmp[n++] = '/';
	else if (i > 0 && path[i - 1] == '/' && n + 1 < sizeof(tmp))
		tmp[n++] = '/';     /* keep "dir/" a directory */
	while (path[i] && n + 1 < sizeof(tmp))
		tmp[n++] = path[i++];
	tmp[n] = '\0';
	memcpy(path, tmp, n + 1);
}

static void url_resolve(const char *base, const char *rel,
			char *out, unsigned int cap)
{
	struct loc_parts bp;
	unsigned int n = 0, i;

	if (cap == 0)
		return;
	if (!rel[0]) {
		url_put(out, cap, &n, base, (unsigned int)strlen(base));
		out[n] = '\0';
		return;
	}
	if (url_has_scheme(rel)) {
		url_put(out, cap, &n, rel, (unsigned int)strlen(rel));
		out[n] = '\0';
		url_normalize(out);
		return;
	}

	loc_split(base, &bp);

	if (rel[0] == '/' && rel[1] == '/') {
		url_put(out, cap, &n, bp.protocol, bp.protocol_len);
		url_put(out, cap, &n, rel, (unsigned int)strlen(rel));
	} else if (rel[0] == '/') {
		url_put(out, cap, &n, bp.protocol, bp.protocol_len);
		url_put(out, cap, &n, "//", 2);
		url_put(out, cap, &n, bp.host, bp.host_len);
		url_put(out, cap, &n, rel, (unsigned int)strlen(rel));
	} else if (rel[0] == '#' || rel[0] == '?') {
		url_put(out, cap, &n, bp.protocol, bp.protocol_len);
		if (bp.host_len || (bp.protocol_len == 5 &&
				    bp.protocol[0] == 'f')) {
			url_put(out, cap, &n, "//", 2);
			url_put(out, cap, &n, bp.host, bp.host_len);
		}
		url_put(out, cap, &n, bp.path, bp.path_len);
		if (rel[0] == '#')
			url_put(out, cap, &n, bp.search, bp.search_len);
		url_put(out, cap, &n, rel, (unsigned int)strlen(rel));
	} else {
		const char *dir_end = bp.path;

		for (i = 0; i < bp.path_len; i++)
			if (bp.path[i] == '/')
				dir_end = bp.path + i + 1;
		if (dir_end == bp.path)
			dir_end = bp.path + bp.path_len;
		url_put(out, cap, &n, bp.protocol, bp.protocol_len);
		if (bp.host_len || (bp.protocol_len == 5 &&
				    bp.protocol[0] == 'f')) {
			url_put(out, cap, &n, "//", 2);
			url_put(out, cap, &n, bp.host, bp.host_len);
		}
		url_put(out, cap, &n, bp.path,
			(unsigned int)(dir_end - bp.path));
		url_put(out, cap, &n, rel, (unsigned int)strlen(rel));
	}
	out[n] = '\0';
	url_normalize(out);
}

static void push_resolved_attr(js_State *state, unsigned int node,
			       const char *name)
{
	static char abs_url[4096];
	const char *v = br_find_attr(D, node, name);

	if (!v || (!v[0] && strcmp(name, "action"))) {
		js_pushstring(state, "");
		return;
	}
	if (!strncmp(v, "data:", 5) || !strncmp(v, "blob:", 5) ||
	    !strncmp(v, "javascript:", 11)) {
		js_pushstring(state, v);
		return;
	}
	url_resolve(current_url ? current_url : "/", v, abs_url,
		    sizeof(abs_url));
	js_pushstring(state, abs_url);
}

/* <a> URL properties are resolved against the page URL, like the DOM. */
static void push_element_url(js_State *state, unsigned int node,
			     const char *name)
{
	char abs_url[512];
	const char *href = br_find_attr(D, node, "href");
	struct loc_parts p;

	if (!href || !href[0]) {
		js_pushstring(state, "");
		return;
	}
	url_resolve(current_url ? current_url : "/", href,
		    abs_url, sizeof(abs_url));
	loc_split(abs_url, &p);
	if (!strcmp(name, "href"))
		js_pushstring(state, abs_url);
	else if (!strcmp(name, "protocol"))
		js_pushlstring(state, p.protocol, (int)p.protocol_len);
	else if (!strcmp(name, "origin"))
		js_pushlstring(state, p.origin ? p.origin : "",
			       (int)p.origin_len);
	else if (!strcmp(name, "host"))
		js_pushlstring(state, p.host ? p.host : "", (int)p.host_len);
	else if (!strcmp(name, "hostname"))
		js_pushlstring(state, p.hostname ? p.hostname : "",
			       (int)p.hostname_len);
	else if (!strcmp(name, "port"))
		js_pushlstring(state, p.port ? p.port : "", (int)p.port_len);
	else if (!strcmp(name, "pathname"))
		js_pushlstring(state, p.path ? p.path : "", (int)p.path_len);
	else if (!strcmp(name, "search"))
		js_pushlstring(state, p.search ? p.search : "",
			       (int)p.search_len);
	else
		js_pushlstring(state, p.hash ? p.hash : "", (int)p.hash_len);
}

static void win_noop(js_State *state)
{
	(void)state;
}

static void timer_add(js_State *state, int repeat)
{
	int i;
	unsigned int ms;

	if (!js_iscallable(state, 1)) {
		js_pushnumber(state, 0);
		return;
	}
	ms = js_isdefined(state, 2) ?
	     (unsigned int)js_tointeger(state, 2) : 0;
	if (repeat && ms == 0)
		ms = 1;
	for (i = 0; i < JS_TIMERS; i++)
		if (!timers[i].used)
			break;
	if (i == JS_TIMERS) {
		js_pushnumber(state, 0);
		return;
	}
	js_copy(state, 1);
	snprintf(timers[i].ref, sizeof(timers[i].ref), "%s",
		 js_ref(state));
	timers[i].used = 1;
	timers[i].repeat = repeat;
	timers[i].interval = ms;
	timers[i].deadline = u_ticks_ms() + ms;
	js_pushnumber(state, i + 1);
}

static void win_settimeout(js_State *state)
{
	timer_add(state, 0);
}

static void win_setinterval(js_State *state)
{
	timer_add(state, 1);
}

static void timer_clear(js_State *state)
{
	int id = js_tointeger(state, 1);

	if (id >= 1 && id <= JS_TIMERS && timers[id - 1].used) {
		js_unref(state, timers[id - 1].ref);
		timers[id - 1].used = 0;
	}
}

static void win_requestanimationframe(js_State *state)
{
	timer_add(state, 0);
}

static void win_performance_now(js_State *state)
{
	js_pushnumber(state, (double)u_ticks_ms());
}

struct computed_prop {
	const char *js;
	const char *css;
};

static const struct computed_prop computed_props[] = {
	{ "display", "display" }, { "position", "position" },
	{ "width", "width" }, { "height", "height" },
	{ "color", "color" }, { "backgroundColor", "background-color" },
	{ "fill", "fill" }, { "stroke", "stroke" },
	{ "fontSize", "font-size" }, { "fontWeight", "font-weight" },
	{ "fontStyle", "font-style" }, { "fontFamily", "font-family" },
	{ "textAlign", "text-align" }, { "float", "float" },
	{ "cssFloat", "float" }, { "clear", "clear" },
	{ "opacity", "opacity" }, { "visibility", "visibility" },
	{ "overflow", "overflow" }, { "whiteSpace", "white-space" },
	{ "textTransform", "text-transform" }, { "boxSizing", "box-sizing" },
	{ "lineHeight", "line-height" }, { "zIndex", "z-index" },
	{ "top", "top" }, { "left", "left" }, { "right", "right" },
	{ "bottom", "bottom" },
	{ "marginTop", "margin-top" }, { "marginRight", "margin-right" },
	{ "marginBottom", "margin-bottom" }, { "marginLeft", "margin-left" },
	{ "paddingTop", "padding-top" }, { "paddingRight", "padding-right" },
	{ "paddingBottom", "padding-bottom" },
	{ "paddingLeft", "padding-left" },
	{ "borderTopWidth", "border-top-width" },
	{ "borderRightWidth", "border-right-width" },
	{ "borderBottomWidth", "border-bottom-width" },
	{ "borderLeftWidth", "border-left-width" },
	{ "borderTopColor", "border-top-color" },
	{ "borderRightColor", "border-right-color" },
	{ "borderBottomColor", "border-bottom-color" },
	{ "borderLeftColor", "border-left-color" },
	{ "backgroundImage", "background-image" },
	{ "backgroundRepeat", "background-repeat" },
	{ "backgroundPosition", "background-position" },
	{ "backgroundSize", "background-size" },
	{ "transform", "transform" },
	{ 0, 0 }
};

static void computed_get(js_State *state)
{
	unsigned int node = node_of(js_currentfunctiondata(state));
	const char *prop = js_tostring(state, 1);
	char buf[192];

	if (host.computed && host.computed(node, prop, buf, sizeof(buf)))
		js_pushstring(state, buf);
	else
		js_pushstring(state, "");
}

static void win_getcomputedstyle(js_State *state)
{
	unsigned int node = 0;
	char buf[192];
	int i;

	if (js_isuserdata(state, 1, "node"))
		node = node_of(js_touserdata(state, 1, "node"));
	js_newobject(state);
	def_func_data(state, "getPropertyValue", computed_get, 1, node + 1);
	for (i = 0; computed_props[i].js; i++) {
		if (!host.computed ||
		    !host.computed(node, computed_props[i].css, buf,
				   sizeof(buf)))
			continue;
		js_pushstring(state, buf);
		js_setproperty(state, -2, computed_props[i].js);
	}
	js_pushstring(state, "");
	js_setproperty(state, -2, "cssText");
}

static void win_matchmedia(js_State *state)
{
	const char *query = js_tostring(state, 1);

	js_newobject(state);
	js_pushboolean(state, br_media_matches(query));
	js_setproperty(state, -2, "matches");
	js_pushstring(state, query);
	js_setproperty(state, -2, "media");
	def_func(state, "addListener", win_noop, 1);
	def_func(state, "removeListener", win_noop, 1);
	def_func(state, "addEventListener", win_noop, 2);
	def_func(state, "removeEventListener", win_noop, 2);
}

static void rellist_supports(js_State *state)
{
	const char *t = js_tostring(state, 1);

	js_pushboolean(state, !strcmp(t, "modulepreload") ||
		       !strcmp(t, "preload") || !strcmp(t, "stylesheet"));
}

/* ---- primitives for js_prelude.js ---- */

/* __nb_http(method, url, contentType, body) -> [status, ctype, url, text].
 * Synchronous: the host fetches through its helpers while the script
 * waits.  A network failure throws (fetch() turns it into a TypeError). */
static void nb_http(js_State *state)
{
	struct js_http_resp r;
	const char *method = js_tostring(state, 1);
	const char *url = js_tostring(state, 2);
	const char *ctype = js_tostring(state, 3);
	const char *body = js_tostring(state, 4);
	const char *headers = js_tostring(state, 5);
	char err[96];
	int rv;

	memset(&r, 0, sizeof(r));
	err[0] = '\0';
	rv = host.http ? host.http(method, url, ctype, body,
				   (unsigned int)strlen(body), headers, &r, err,
				   (int)sizeof(err)) : -1;
	/* The budget covers running JavaScript, not the network wait. */
	js_setlimit(state, JS_RUN_LIMIT, 0);
	if (rv != 0) {
		free(r.body);
		js_typeerror(state, "network error: %s",
			     err[0] ? err : "fetch failed");
	}
	js_newarray(state);
	js_pushnumber(state, r.status);
	js_setindex(state, -2, 0);
	js_pushstring(state, r.ctype);
	js_setindex(state, -2, 1);
	js_pushstring(state, r.url);
	js_setindex(state, -2, 2);
	js_pushlstring(state, r.body ? r.body : "", (int)r.len);
	js_setindex(state, -2, 3);
	free(r.body);
}

#define JS_STORAGE_MAX (1024u * 1024u)

/* __nb_storage(kind) -> text, __nb_storage(kind, text) stores it. */
static void nb_storage(js_State *state)
{
	int kind = js_tointeger(state, 1);
	char *buf;
	int n;

	if (js_isstring(state, 2)) {
		if (host.storage)
			host.storage(kind, js_tostring(state, 2), 0, 0);
		js_pushundefined(state);
		return;
	}
	/* Allocate what the store holds (a size query), not the 1 MB cap:
	 * this runs once per document on a page heap that may be full. */
	n = host.storage ? host.storage(kind, 0, 0, 0) : 0;
	if (n == 0) {
		js_pushstring(state, "");
		return;
	}
	if (n < 0 || n > (int)JS_STORAGE_MAX)
		n = (int)JS_STORAGE_MAX;
	buf = (char *)malloc((unsigned int)n);
	n = buf ? host.storage(kind, 0, buf, n) : -1;
	if (n > 0)
		js_pushlstring(state, buf, n);
	else
		js_pushstring(state, "");
	free(buf);
}

static void url_resolve(const char *base, const char *rel,
			char *out, unsigned int cap);

/* __nb_media_call(element, op): the prelude's HTMLMediaElement methods.
 * Returns 1 when the call was accepted (play()/load() start loading), 0 for
 * a non-media element or an unknown op. */
static void nb_media_call(js_State *state)
{
	unsigned int node;
	const char *op;

	if (!js_isuserdata(state, 1, "node")) {
		js_pushboolean(state, 0);
		return;
	}
	/* arg_node() returns the wrapper handle (node + 1). */
	node = arg_node(state, 1) - 1;
	op = js_tostring(state, 2);
	if (!D || node >= D->nnode || D->nodes[node].type != BR_NODE_ELEM ||
	    D->nodes[node].tag != BR_TAG_AUDIO) {
		js_pushboolean(state, 0);
		return;
	}
	if (!strcmp(op, "play")) {
		js_pushboolean(state, host.media_play &&
				      host.media_play(node) == 0);
		return;
	}
	if (!strcmp(op, "pause")) {
		if (host.media_pause)
			host.media_pause(node);
		js_pushboolean(state, 1);
		return;
	}
	if (!strcmp(op, "load")) {
		if (host.media_load)
			host.media_load(node);
		js_pushboolean(state, 1);
		return;
	}
	js_pushboolean(state, 0);
}

static void nb_resolve(js_State *state)
{
	char out[512];

	url_resolve(js_tostring(state, 1), js_tostring(state, 2), out,
		    sizeof(out));
	js_pushstring(state, out);
}

static void nb_scroll_get(js_State *state)
{
	js_pushnumber(state, host.scroll_get ? host.scroll_get() : 0);
}

/* __nb_visrect(node|undefined, root|undefined, ml, mt, mr, mb): viewport-
 * relative intersection rectangle (or null) for IntersectionObserver. */
static void nb_visrect(js_State *state)
{
	unsigned int node = ~0u, root = ~0u;
	int margins[4] = {0, 0, 0, 0};
	int x = 0, y = 0, w = 0, h = 0, i;

	if (js_isobject(state, 1) && js_isuserdata(state, 1, "node"))
		node = arg_node(state, 1) - 1;
	if (js_isobject(state, 2) && js_isuserdata(state, 2, "node"))
		root = arg_node(state, 2) - 1;
	for (i = 0; i < 4; i++)
		if (js_isnumber(state, 3 + i))
			margins[i] = (int)js_tonumber(state, 3 + i);
	if (!host.visible_rect ||
	    !host.visible_rect(node, root, margins, &x, &y, &w, &h)) {
		js_pushnull(state);
		return;
	}
	js_newobject(state);
	js_pushnumber(state, x); js_setproperty(state, -2, "x");
	js_pushnumber(state, y); js_setproperty(state, -2, "y");
	js_pushnumber(state, y); js_setproperty(state, -2, "top");
	js_pushnumber(state, x); js_setproperty(state, -2, "left");
	js_pushnumber(state, x + w); js_setproperty(state, -2, "right");
	js_pushnumber(state, y + h); js_setproperty(state, -2, "bottom");
	js_pushnumber(state, w); js_setproperty(state, -2, "width");
	js_pushnumber(state, h); js_setproperty(state, -2, "height");
}

static void nb_scroll_set(js_State *state)
{
	if (host.scroll_set)
		host.scroll_set((int)js_tonumber(state, 1));
}

/* __nb_history(op, ...):
 *   "length" -> entry count, "state" -> serialized state JSON
 *   "push"/"replace", url, stateJson -> boolean success
 *   "go", delta -> schedule a traversal of the host history stack. */
static void nb_history(js_State *state)
{
	const char *op = js_tostring(state, 1);

	if (!strcmp(op, "length")) {
		js_pushnumber(state, host.history_length ?
			      host.history_length() : 1);
		return;
	}
	if (!strcmp(op, "state")) {
		const char *s = host.history_state ? host.history_state() : "";
		js_pushstring(state, s ? s : "");
		return;
	}
	if (!strcmp(op, "go")) {
		int delta = (int)js_tointeger(state, 2);

		if (host.history_go)
			host.history_go(delta);
		js_pushundefined(state);
		return;
	}
	if (!strcmp(op, "push") || !strcmp(op, "replace")) {
		const char *url = js_tostring(state, 2);
		const char *st = js_tostring(state, 3);
		static char abs[4096];
		const char *a;
		int rv;

		if (!current_url) {
			js_pushboolean(state, 0);
			return;
		}
		if (current_url[0] == '/' && !strncmp(url, "file://", 7) &&
		    url[7] == '/')
			url += 7;
		url_resolve(current_url, url, abs, sizeof(abs));
		a = abs;
		if (current_url[0] == '/' && !strncmp(a, "file://", 7) &&
		    a[7] == '/')
			a += 7;
		rv = host.history_update ?
			host.history_update(a, st, !strcmp(op, "replace")) : -1;
		if (rv == 0)
			current_url = host.page_url;
		js_pushboolean(state, rv == 0);
		return;
	}
	js_pushundefined(state);
}

/* __nb_clipboard([text]): with a string stores it and returns true;
 * without one returns the stored clipboard text. */
static void nb_clipboard(js_State *state)
{
	if (js_isstring(state, 1)) {
		const char *s = js_tostring(state, 1);
		int rv = host.clipboard_set ?
			host.clipboard_set(s, (unsigned int)strlen(s)) : -1;

		js_pushboolean(state, rv == 0);
		return;
	}
	{
		int n = host.clipboard_get ? host.clipboard_get(0, 0) : 0;
		char *buf;

		if (n <= 0) {
			js_pushstring(state, "");
			return;
		}
		buf = (char *)malloc((unsigned int)n + 1);
		if (!buf) {
			js_pushstring(state, "");
			return;
		}
		n = host.clipboard_get(buf, n + 1);
		if (n < 0)
			n = 0;
		buf[n] = '\0';
		js_pushlstring(state, buf, n);
		free(buf);
	}
}

extern const char js_prelude_source[];

static void install_prelude(js_State *state)
{
	js_newcfunction(state, nb_scroll_get, "__nb_scroll_get", 0);
	js_defglobal(state, "__nb_scroll_get", 0);
	js_newcfunction(state, nb_scroll_set, "__nb_scroll_set", 1);
	js_defglobal(state, "__nb_scroll_set", 0);
	js_newcfunction(state, nb_visrect, "__nb_visrect", 6);
	js_defglobal(state, "__nb_visrect", 0);
	js_newcfunction(state, nb_http, "__nb_http", 5);
	js_defglobal(state, "__nb_http", 0);
	js_newcfunction(state, nb_storage, "__nb_storage", 2);
	js_defglobal(state, "__nb_storage", 0);
	js_newcfunction(state, nb_resolve, "__nb_resolve", 2);
	js_defglobal(state, "__nb_resolve", 0);
	js_newcfunction(state, nb_media_call, "__nb_media_call", 2);
	js_defglobal(state, "__nb_media_call", 0);
	js_newcfunction(state, nb_history, "__nb_history", 3);
	js_defglobal(state, "__nb_history", 0);
	js_newcfunction(state, nb_clipboard, "__nb_clipboard", 1);
	js_defglobal(state, "__nb_clipboard", 0);
	js_getregistry(state, "nodeproto");
	js_defglobal(state, "__nb_nodeproto", 0);
	if (js_ploadstring(state, "[prelude]", js_prelude_source)) {
		report_top(state);
		return;
	}
	js_pushundefined(state);
	if (js_pcall(state, 0))
		report_top(state);
	else
		js_pop(state, 1);
}

static void install_globals(js_State *state)
{
	unsigned int h;

	/* Shared prototype of the node/style/dataset wrappers. */
	js_newobject(state);
	js_setregistry(state, "wrapproto");
	/* DOM node wrappers: their own prototype, so the prelude can add the
	 * Element methods there without touching style/dataset objects. */
	js_newobject(state);
	js_setregistry(state, "nodeproto");
	js_newobject(state);
	def_func(state, "getElementById", doc_getelementbyid, 1);
	def_func(state, "createElement", doc_create_element, 1);
	def_func(state, "createTextNode", doc_create_text, 1);
	def_func(state, "createComment", doc_create_comment, 1);
	def_func(state, "createDocumentFragment", doc_create_fragment, 0);
	def_func(state, "createAttribute", doc_create_attribute, 1);
	def_func(state, "getElementsByTagName", doc_getelementsbytagname, 1);
	def_func(state, "getElementsByClassName", doc_getelementsbyclassname, 1);
	def_func(state, "querySelector", doc_queryselector, 1);
	def_func(state, "querySelectorAll", doc_queryselectorall, 1);
	def_func(state, "addEventListener", doc_addlistener, 2);
	def_func(state, "removeEventListener", doc_removelistener, 2);
	def_func(state, "dispatchEvent", doc_dispatchevent, 1);
	def_func(state, "createEvent", doc_createevent, 1);

	h = br_find_tag(D, BR_TAG_HTML);
	if (!h && D->nnode > 1)
		h = D->nodes[0].first ? D->nodes[0].first + 1 : 0;
	push_node(state, h);
	js_setproperty(state, -2, "documentElement");
	h = br_find_tag(D, BR_TAG_BODY);
	push_node(state, h);
	js_setproperty(state, -2, "body");
	h = br_find_tag(D, BR_TAG_HEAD);
	push_node(state, h);
	js_setproperty(state, -2, "head");
	js_pushnumber(state, 9);
	js_setproperty(state, -2, "nodeType");
	js_pushstring(state, "#document");
	js_setproperty(state, -2, "nodeName");
	js_pushnull(state);
	js_setproperty(state, -2, "ownerDocument");
	js_pushstring(state, "CSS1Compat");
	js_setproperty(state, -2, "compatMode");
	js_pushstring(state, D->title);
	js_setproperty(state, -2, "title");
	js_pushstring(state, "loading");
	js_setproperty(state, -2, "readyState");
	js_pushnull(state);
	js_setproperty(state, -2, "currentScript");
	js_newcfunction(state, document_cookie_get, "get cookie", 0);
	js_newcfunction(state, document_cookie_set, "set cookie", 1);
	js_defaccessor(state, -3, "cookie", 0);
	js_newcfunction(state, location_get, "get URL", 0);
	js_pushundefined(state);
	js_defaccessor(state, -3, "URL", 0);
	js_newcfunction(state, location_get, "get baseURI", 0);
	js_pushundefined(state);
	js_defaccessor(state, -3, "baseURI", 0);
	js_defglobal(state, "document", JS_DONTENUM);

	js_newobject(state);
	js_newcfunction(state, console_log, "log", 0);
	js_setproperty(state, -2, "log");
	js_defglobal(state, "console", JS_DONTENUM);

	js_newcfunction(state, js_alert, "alert", 1);
	js_defglobal(state, "alert", JS_DONTENUM);

	js_newcfunction(state, event_call, "Event", 1);
	js_defglobal(state, "Event", JS_DONTENUM);
	js_newcfunction(state, custom_event_call, "CustomEvent", 1);
	js_defglobal(state, "CustomEvent", JS_DONTENUM);
	js_newcfunction(state, mouse_event_call, "MouseEvent", 1);
	js_defglobal(state, "MouseEvent", JS_DONTENUM);

	push_location(state);
	js_defglobal(state, "location", JS_DONTENUM);

	js_newobject(state);
	js_pushstring(state, "Mozilla/5.0 (X11; Linux i686) NebOS/0.2");
	js_setproperty(state, -2, "userAgent");
	js_pushstring(state, "NebOS");
	js_setproperty(state, -2, "platform");
	js_pushstring(state, "en-US");
	js_setproperty(state, -2, "language");
	js_defglobal(state, "navigator", JS_DONTENUM);

	js_newobject(state);
	js_defglobal(state, "history", JS_DONTENUM);

	def_global_func(state, "matchMedia", win_matchmedia, 1);
	def_global_func(state, "getComputedStyle", win_getcomputedstyle, 1);
	def_global_func(state, "addEventListener", win_addlistener, 2);
	def_global_func(state, "removeEventListener", win_removelistener, 2);
	def_global_func(state, "dispatchEvent", win_dispatchevent, 1);
	def_global_func(state, "scrollTo", win_noop, 2);
	def_global_func(state, "scrollBy", win_noop, 2);
	def_global_func(state, "setTimeout", win_settimeout, 1);
	def_global_func(state, "setInterval", win_setinterval, 1);
	def_global_func(state, "clearTimeout", timer_clear, 1);
	def_global_func(state, "clearInterval", timer_clear, 1);
	def_global_func(state, "requestAnimationFrame", win_requestanimationframe, 1);
	def_global_func(state, "cancelAnimationFrame", timer_clear, 1);

	js_newobject(state);
	def_func(state, "now", win_performance_now, 0);
	js_newobject(state);
	js_setproperty(state, -2, "timing");
	js_defglobal(state, "performance", JS_DONTENUM);

	js_pushnumber(state, host.width ? (int)host.width : 1024);
	js_defglobal(state, "innerWidth", JS_DONTENUM);
	js_pushnumber(state, host.height ? (int)host.height : 768);
	js_defglobal(state, "innerHeight", JS_DONTENUM);
	js_pushnumber(state, 0);
	js_defglobal(state, "pageXOffset", JS_DONTENUM);
	js_pushnumber(state, 0);
	js_defglobal(state, "pageYOffset", JS_DONTENUM);
	js_pushnumber(state, 0);
	js_defglobal(state, "scrollX", JS_DONTENUM);
	js_pushnumber(state, 0);
	js_defglobal(state, "scrollY", JS_DONTENUM);
	js_pushnumber(state, 1);
	js_defglobal(state, "devicePixelRatio", JS_DONTENUM);

	js_pushglobal(state);
	js_defglobal(state, "window", JS_DONTENUM);
	js_pushglobal(state);
	js_defglobal(state, "globalThis", JS_DONTENUM);

	js_getglobal(state, "document");
	js_getglobal(state, "location");
	js_setproperty(state, -2, "location");
	js_pop(state, 1);
	js_getglobal(state, "document");
	js_pushglobal(state);
	js_setproperty(state, -2, "defaultView");
	js_pop(state, 1);
}

/* ---- import maps ----
 *
 * <script type="importmap"> JSON: "imports" and "scopes" (string to
 * string), kept as (scope, key, value) triples in a static pool.  Keys and
 * values are resolved against the page when they are URL-like, so lookup is
 * a plain string match: an exact key, or the longest key ending in "/" that
 * prefixes the specifier.  GitHub's React bundles import "react" this way. */
#define IMAP_MAX  512
#define IMAP_POOL 65536
struct imap_ent {
	unsigned int scope;     /* pool offset, 0 = top-level imports */
	unsigned int key;
	unsigned int val;
};
static struct imap_ent imap[IMAP_MAX];
static unsigned int nimap;
static char imap_pool[IMAP_POOL];
static unsigned int imap_used;

static int url_like(const char *s)
{
	unsigned int i = 0;

	if (s[0] == '/' || (s[0] == '.' && (s[1] == '/' ||
	    (s[1] == '.' && s[2] == '/'))))
		return 1;
	while ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
	       (i && ((s[i] >= '0' && s[i] <= '9') || s[i] == '+' ||
		      s[i] == '-' || s[i] == '.')))
		i++;
	return i > 0 && s[i] == ':';
}

static unsigned int imap_store(const char *v, int resolve, const char *base)
{
	static char tmp[2048];
	unsigned int n, off;

	if (resolve && url_like(v)) {
		url_resolve(base, v, tmp, sizeof(tmp));
		v = tmp;
	}
	n = (unsigned int)strlen(v) + 1;
	if (imap_used == 0)
		imap_used = 1;          /* offset 0 = none */
	if (imap_used + n > IMAP_POOL)
		return 0;
	off = imap_used;
	memcpy(imap_pool + off, v, n);
	imap_used += n;
	return off;
}

/* Parse one JSON string at *p (on the opening quote) into out. */
static int jstr(const char **p, const char *end, char *out, unsigned int cap)
{
	const char *s = *p;
	unsigned int n = 0;

	if (s >= end || *s != '"')
		return -1;
	s++;
	while (s < end && *s != '"') {
		char c = *s++;

		if (c == '\\' && s < end) {
			c = *s++;
			if (c == 'n') c = '\n';
			else if (c == 't') c = '\t';
			else if (c == 'u' && s + 4 <= end) {
				unsigned int v = 0, k;

				for (k = 0; k < 4; k++) {
					char h = s[k];
					v = v * 16 + (unsigned int)(h >= 'a' ? h - 'a' + 10 :
						h >= 'A' ? h - 'A' + 10 : h - '0');
				}
				s += 4;
				c = v < 128 ? (char)v : '?';
			}
		}
		if (n + 1 < cap)
			out[n++] = c;
	}
	out[n] = '\0';
	if (s >= end)
		return -1;
	*p = s + 1;
	return 0;
}

static const char *jws(const char *s, const char *end)
{
	while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' ||
			   *s == '\r' || *s == ','  || *s == ':'))
		s++;
	return s;
}

/* Skip any JSON value. */
static const char *jskip(const char *s, const char *end)
{
	int depth = 0;
	char tmp[2];

	do {
		s = jws(s, end);
		if (s >= end)
			return end;
		if (*s == '"') {
			if (jstr(&s, end, tmp, sizeof(tmp)))
				return end;
			continue;
		}
		if (*s == '{' || *s == '[')
			depth++;
		else if (*s == '}' || *s == ']')
			depth--;
		s++;
	} while (depth > 0);
	return s;
}

/* {"key": "value", ...} into the table under `scope`. */
static const char *imap_object(const char *s, const char *end,
			       unsigned int scope, const char *base)
{
	static char key[1024], val[2048];

	s = jws(s, end);
	if (s >= end || *s != '{')
		return jskip(s, end);
	s++;
	for (;;) {
		s = jws(s, end);
		if (s >= end || *s == '}')
			return s < end ? s + 1 : end;
		if (jstr(&s, end, key, sizeof(key)))
			return end;
		s = jws(s, end);
		if (s < end && *s == '"') {
			if (jstr(&s, end, val, sizeof(val)))
				return end;
			if (nimap < IMAP_MAX) {
				struct imap_ent *e = &imap[nimap];

				e->scope = scope;
				e->key = imap_store(key, 1, base);
				e->val = imap_store(val, 1, base);
				if (e->key && e->val)
					nimap++;
			}
		} else {
			s = jskip(s, end);
		}
	}
}

void js_browser_importmap(const char *json, unsigned int len,
			  const char *base)
{
	const char *s = json, *end = json + len;
	static char key[1024];

	s = jws(s, end);
	if (s >= end || *s != '{')
		return;
	s++;
	for (;;) {
		s = jws(s, end);
		if (s >= end || *s == '}')
			return;
		if (jstr(&s, end, key, sizeof(key)))
			return;
		if (!strcmp(key, "imports")) {
			s = imap_object(s, end, 0, base);
		} else if (!strcmp(key, "scopes")) {
			s = jws(s, end);
			if (s >= end || *s != '{') {
				s = jskip(s, end);
				continue;
			}
			s++;
			for (;;) {
				unsigned int sc;

				s = jws(s, end);
				if (s >= end || *s == '}') {
					s++;
					break;
				}
				if (jstr(&s, end, key, sizeof(key)))
					return;
				sc = imap_store(key, 1, base);
				s = imap_object(s, end, sc ? sc : 0xFFFFFFFFu,
						base);
			}
		} else {
			s = jskip(s, end);
		}
	}
}

/* Longest match of spec among the entries of one scope; 1 when mapped. */
static int imap_lookup(const char *spec, unsigned int scope, char *out,
		       unsigned int cap)
{
	unsigned int i, best = 0, best_len = 0;
	int found = 0;

	for (i = 0; i < nimap; i++) {
		const char *k;
		unsigned int kl;

		if (imap[i].scope != scope)
			continue;
		k = imap_pool + imap[i].key;
		kl = (unsigned int)strlen(k);
		if (!strcmp(k, spec)) {
			snprintf(out, cap, "%s", imap_pool + imap[i].val);
			return 1;
		}
		if (kl && k[kl - 1] == '/' && !strncmp(spec, k, kl) &&
		    kl > best_len) {
			best = i;
			best_len = kl;
			found = 1;
		}
	}
	if (!found)
		return 0;
	snprintf(out, cap, "%s%s", imap_pool + imap[best].val, spec + best_len);
	return 1;
}

static int module_resolve(const char *base, const char *name, char *out,
			  unsigned int cap)
{
	static char abs_spec[2048];
	const char *b = base && base[0] ? base :
			(current_url ? current_url : "");
	const char *spec = name;

	if (url_like(name)) {
		url_resolve(b, name, abs_spec, sizeof(abs_spec));
		spec = abs_spec;
	}
	if (nimap) {
		unsigned int i, best_scope = 0, best_len = 0;

		/* The most specific scope whose prefix matches the importer. */
		for (i = 0; i < nimap; i++) {
			const char *sc;
			unsigned int sl;

			if (!imap[i].scope || imap[i].scope == 0xFFFFFFFFu)
				continue;
			sc = imap_pool + imap[i].scope;
			sl = (unsigned int)strlen(sc);
			if (sl > best_len && !strncmp(b, sc, sl)) {
				best_scope = imap[i].scope;
				best_len = sl;
			}
		}
		if (best_scope && imap_lookup(spec, best_scope, out, cap))
			return 0;
		if (imap_lookup(spec, 0, out, cap))
			return 0;
	}
	if (spec == abs_spec)
		snprintf(out, cap, "%s", abs_spec);
	else
		url_resolve(b, name, out, cap);
	return 0;
}

void js_browser_set_ready_state(const char *state_name)
{
	if (!J || !D)
		return;
	js_getglobal(J, "document");
	js_pushstring(J, state_name);
	js_setproperty(J, -2, "readyState");
	js_pop(J, 1);
	if (strcmp(state_name, "loading"))
		js_browser_event(JS_TARGET_DOCUMENT, "readystatechange", 0, 0);
}

void js_browser_document_event(const char *type)
{
	if (J && D)
		js_browser_event(JS_TARGET_DOCUMENT, type, 1, 0);
}

static char *module_load(const char *url, unsigned int *len)
{
	char *src;

	if (!host.load_script)
		return 0;
	/* A local page's URLs resolve to file:///path; the host reads paths. */
	src = host.load_script(!strncmp(url, "file:///", 8) ? url + 7 : url,
			       len);
	if (J)
		js_setlimit(J, JS_RUN_LIMIT, 0);
	if (!src && host.report) {
		char msg[600];

		snprintf(msg, sizeof(msg), "Cannot load module %s", url);
		host.report(msg);
	}
	return src;
}

int js_browser_start(struct br_doc *doc, const struct js_browser_host *h)
{
	if (!doc || !h)
		return -1;
	D = doc;
	host = *h;
	host_changed_orig = host.changed;
	host.changed = dom_changed;
	dom_dirty = 0;
	current_url = h->page_url;
	panic_armed = 0;
	memset(timers, 0, sizeof(timers));
	memset(listeners, 0, sizeof(listeners));
	nimap = 0;
	imap_used = 0;
	ndyn_scripts = 0;
	{
		/* The parser's scripts are the browser's to run. */
		unsigned int i;

		for (i = 0; i < D->nnode; i++)
			if (D->nodes[i].type == BR_NODE_ELEM &&
			    D->nodes[i].tag == BR_TAG_SCRIPT)
				D->nodes[i].flags |= BR_NODE_SCRIPT_DONE;
	}
	memset(events, 0, sizeof(events));
	memset(event_templates, 0, sizeof(event_templates));

	/* Classic scripts are sloppy by default in browsers; strict mode is
	 * opt-in via a "use strict" directive. */
	J = js_newstate(0, 0, 0);
	if (!J)
		return -1;
	js_setreport(J, report_cb);
	js_atpanic(J, panic_cb);
	js_setmodulehost(J, module_resolve, module_load);
	install_globals(J);
	js_setlimit(J, JS_RUN_LIMIT, 0);
	install_prelude(J);
	return 0;
}

void js_browser_stop(void)
{
	if (J)
		js_freestate(J);
	J = 0;
	D = 0;
	current_url = 0;
	panic_armed = 0;
	memset(timers, 0, sizeof(timers));
}

int js_browser_active(void)
{
	return J != 0;
}

static void report_top(js_State *state)
{
	const char *msg;

	/* An "interrupted" error leaves the deadline expired: formatting the
	 * error runs JavaScript (toString), which would be interrupted too. */
	js_setlimit(state, 0, 0);

	/* Reading `stack` runs page code (a getter, a Proxy) and can throw
	 * again -- a TracedError from DoubleVerify's ad tag on theverge.com
	 * did.  Outside any try frame that was an abort(). */
	if (js_try(state)) {
		/* The throw unwound this frame: the error and the new
		 * exception are on the stack. */
		js_pop(state, 2);
		if (host.report)
			host.report("JavaScript error (unreadable error value)");
		return;
	}
	js_getproperty(state, -1, "stack");
	js_endtry(state);
	if (js_isstring(state, -1)) {
		/* QuickJS's stack is only the frames: lead with
		 * "Name: message" like the MuJS reports did. */
		char buf[768];
		const char *head = js_trystring(state, -2, "JavaScript error");

		snprintf(buf, sizeof(buf), "%s\n%s", head,
			 js_tostring(state, -1));
		msg = buf;
		if (host.report)
			host.report(msg);
		js_pop(state, 1);
	} else {
		js_pop(state, 1);
		msg = js_trystring(state, -1, "JavaScript error");
		if (host.report)
			host.report(msg);
	}
	js_pop(state, 1);
}

void js_browser_window_event(const char *type)
{
	if (J && D)
		js_browser_event(JS_TARGET_WINDOW, type, 0, 0);
}

void js_browser_hashchange(void)
{
	hash_pending = 1;
}

/* The host traversed to another history entry in the same document: update
 * history.state and fire popstate (the prelude parses the state JSON and
 * dispatches the event, so listener dispatch uses the normal window path). */
void js_browser_history_event(const char *state)
{
	if (!J || !D)
		return;
	js_setlimit(J, JS_RUN_LIMIT, 0);
	js_getglobal(J, "__nb_history_pop");
	if (!js_iscallable(J, -1)) {
		js_pop(J, 1);
		return;
	}
	js_pushundefined(J);
	js_pushstring(J, state ? state : "");
	if (js_pcall(J, 1))
		report_top(J);
	else
		js_pop(J, 1);
	js_runjobs(J);
}

static int scroll_check_pending;

void js_browser_scroll_changed(void)
{
	scroll_check_pending = 1;
}

static void call_global_hook(const char *name)
{
	js_setlimit(J, JS_RUN_LIMIT, 0);
	js_getglobal(J, name);
	if (!js_iscallable(J, -1)) {
		js_pop(J, 1);
		return;
	}
	js_pushundefined(J);
	if (js_pcall(J, 0))
		report_top(J);
	else
		js_pop(J, 1);
}

void js_browser_tick(void)
{
	unsigned int now;
	int i, ran = 0;

	if (!J)
		return;
	if (ndyn_scripts) {
		scripts_run_queued();
		if (!J)
			return;
	}
	if (hash_pending) {
		hash_pending = 0;
		js_browser_event(JS_TARGET_WINDOW, "hashchange", 0, 0);
		if (!J)
			return;
	}
	if (scroll_check_pending) {
		scroll_check_pending = 0;
		call_global_hook("__nb_io_check");
		if (!J)
			return;
	}
	if (dom_dirty) {
		dom_dirty = 0;
		call_global_hook("__nb_ce_scan");
		if (!J)
			return;
		scroll_check_pending = 0;
		call_global_hook("__nb_io_check");
		if (!J)
			return;
	}
	now = u_ticks_ms();
	for (i = 0; i < JS_TIMERS; i++) {
		if (!timers[i].used ||
		    (int)(now - timers[i].deadline) < 0)
			continue;
		js_setlimit(J, JS_RUN_LIMIT, 0);
		js_getregistry(J, timers[i].ref);
		if (!js_iscallable(J, -1)) {
			js_pop(J, 1);
			js_unref(J, timers[i].ref);
			timers[i].used = 0;
			continue;
		}
		js_pushundefined(J);
		if (js_pcall(J, 0))
			report_top(J);
		else
			js_pop(J, 1);
		if (timers[i].used) {
			if (timers[i].repeat)
				timers[i].deadline = now + timers[i].interval;
			else {
				js_unref(J, timers[i].ref);
				timers[i].used = 0;
			}
		}
		if (++ran >= JS_TIMERS_PER_TICK)
			break;
	}
	js_runjobs(J);
}

/* ---- Script elements inserted by script ----
 *
 * A <script> created by createElement and inserted into the document runs
 * once: an inline one at once, inside the insertion call (jQuery's
 * globalEval appends a script with `text` and removes it again), an
 * external or module one from the next tick, after a blocking fetch
 * through host.load_script, followed by a `load` or `error` event on the
 * element (script loaders, consent managers and ad tags wait for it;
 * golem.de's consent page reported "The script could not be loaded").
 * Parser-created and innerHTML-created scripts are marked started and never
 * run this way. */

static int node_connected(unsigned int node)
{
	unsigned int a = node, c;

	if (node == 0)
		return 1;
	while (a && a < D->nnode && D->nodes[a].parent)
		a = D->nodes[a].parent;
	for (c = D->nodes[0].first; c; c = D->nodes[c].next)
		if (c == a)
			return 1;
	return 0;
}

/* 1 classic, 2 module, 0 not JavaScript (JSON, templates, importmaps). */
static int script_kind(unsigned int node)
{
	const char *t = br_find_attr(D, node, "type");
	char low[48];
	unsigned int i;

	if (!t || !t[0])
		return 1;
	for (i = 0; t[i] && i + 1 < sizeof(low); i++)
		low[i] = (char)(t[i] >= 'A' && t[i] <= 'Z' ? t[i] + 32 : t[i]);
	low[i] = '\0';
	if (!strcmp(low, "module"))
		return 2;
	if (strstr(low, "javascript") || strstr(low, "ecmascript"))
		return 1;
	return 0;
}

static void scripts_start(unsigned int node);

static void scripts_walk(unsigned int root, int mark_only)
{
	unsigned int n = root;

	if (root >= D->nnode)
		return;
	while (n) {
		struct br_node *nd = &D->nodes[n];

		if (nd->type == BR_NODE_ELEM && nd->tag == BR_TAG_SCRIPT &&
		    !(nd->flags & BR_NODE_SCRIPT_DONE)) {
			const char *src = br_find_attr(D, n, "src");

			/* An empty inline script is not started yet: it runs
			 * once text is added (scripts_inserted() from the
			 * text/child setters). */
			if (mark_only || (src && src[0]) || nd->first) {
				nd->flags |= BR_NODE_SCRIPT_DONE;
				if (!mark_only)
					scripts_start(n);
			}
		}
		/* pre-order within the subtree of root */
		if (nd->first) {
			n = nd->first;
			continue;
		}
		while (n && n != root && !D->nodes[n].next)
			n = D->nodes[n].parent;
		if (!n || n == root)
			break;
		n = D->nodes[n].next;
	}
}

static void scripts_mark_done(unsigned int node)
{
	if (D && node < D->nnode) {
		unsigned int c;

		for (c = D->nodes[node].first; c; c = D->nodes[c].next)
			scripts_walk(c, 1);
	}
}

static void scripts_start(unsigned int node)
{
	const char *src = br_find_attr(D, node, "src");
	int kind = script_kind(node);

	if (!kind)
		return;
	if ((src && src[0]) || kind == 2) {
		if (ndyn_scripts < DYN_SCRIPT_MAX)
			dyn_scripts[ndyn_scripts++] = node;
		return;
	}
	{
		unsigned int cap = D->text_used + 1;
		char *buf = (char *)malloc(cap < 32 ? 32 : cap);

		if (!buf)
			return;
		br_text_content(D, node, buf, cap < 32 ? 32 : cap);
		if (buf[0]) {
			/* Nested inside the calling script: a protected
			 * call, errors are reported and do not propagate. */
			if (js_ploadstring(J, "[inserted]", buf)) {
				report_top(J);
			} else {
				js_pushundefined(J);
				if (js_pcall(J, 0))
					report_top(J);
				else
					js_pop(J, 1);
			}
		}
		free(buf);
	}
}

static void scripts_inserted(unsigned int handle)
{
	unsigned int node;

	if (!handle || !D)
		return;
	node = handle - 1;
	if (node >= D->nnode || !node_connected(node))
		return;
	scripts_walk(node, 0);
}

/* Fetch and run the queued external/module scripts (from the tick). */
static void scripts_run_queued(void)
{
	while (ndyn_scripts > 0 && J && D) {
		unsigned int node = dyn_scripts[0], len = 0;
		const char *src;
		char url[2048];
		char *text = 0;
		int kind, ok = 0, i;

		for (i = 1; i < ndyn_scripts; i++)
			dyn_scripts[i - 1] = dyn_scripts[i];
		ndyn_scripts--;
		if (node >= D->nnode)
			continue;
		kind = script_kind(node);
		src = br_find_attr(D, node, "src");
		if (src && src[0]) {
			url_resolve(current_url, src, url, sizeof(url));
			if (host.load_script)
				text = host.load_script(
					!strncmp(url, "file:///", 8) ? url + 7 :
					url, &len);
		} else {
			unsigned int cap = D->text_used + 1;

			snprintf(url, sizeof(url), "%s",
				 current_url ? current_url : "[inline]");
			text = (char *)malloc(cap < 32 ? 32 : cap);
			if (text)
				br_text_content(D, node, text,
						cap < 32 ? 32 : cap);
		}
		if (text) {
			js_browser_set_current_script(kind == 1 ? node : 0);
			ok = (kind == 2 ? js_browser_run_module(text, url) :
			      js_browser_run(text, url)) == 0;
			js_browser_set_current_script(0);
			free(text);
		}
		if (!J || !D)
			return;
		js_browser_event(node, ok || !(src && src[0]) ? "load" :
				 "error", 0, 0);
	}
}

static void document_cookie_get(js_State *state)
{
	char buf[4096];
	int n = host.cookie ? host.cookie(0, buf, (int)sizeof(buf)) : 0;

	js_pushlstring(state, buf, n > 0 ? n : 0);
}

static void document_cookie_set(js_State *state)
{
	if (host.cookie)
		host.cookie(js_tostring(state, 1), 0, 0);
}

void js_browser_set_current_script(unsigned int node)
{
	if (!J || !D)
		return;
	js_getglobal(J, "document");
	if (node && node < D->nnode)
		push_node(J, node + 1);
	else
		js_pushnull(J);
	js_setproperty(J, -2, "currentScript");
	js_pop(J, 1);
}

int js_browser_run(const char *source, const char *url)
{
	int r;

	if (!J || !D)
		return -1;

	js_setlimit(J, JS_RUN_LIMIT, 0);

	panic_armed = 1;
	if (setjmp(panic_env)) {
		panic_armed = 0;
		if (host.report)
			host.report("uncaught JavaScript exception");
		/* The try/exception stack is unusable after a panic.  Leak the
		 * state; the page heap reset on navigation reclaims it. */
		J = 0;
		D = 0;
		return -1;
	}

	if (js_ploadstring(J, url ? url : "[inline]", source)) {
		report_top(J);
		panic_armed = 0;
		return -1;
	}
	js_pushundefined(J);
	r = js_pcall(J, 0);
	if (r) {
		report_top(J);
		panic_armed = 0;
		return -1;
	}
	js_pop(J, 1);
	js_runjobs(J);
	panic_armed = 0;
	return 0;
}

/* Run a <script type="module">: imports are resolved against `url` and
 * loaded through host.load_script. */
int js_browser_run_module(const char *source, const char *url)
{
	if (!J || !D)
		return -1;
	js_setlimit(J, JS_RUN_LIMIT, 0);
	panic_armed = 1;
	if (setjmp(panic_env)) {
		panic_armed = 0;
		if (host.report)
			host.report("uncaught JavaScript exception");
		J = 0;
		D = 0;
		return -1;
	}
	if (js_ploadmodule(J, url ? url : "[module]", source)) {
		report_top(J);
		panic_armed = 0;
		return -1;
	}
	js_pop(J, 1);
	panic_armed = 0;
	return 0;
}
