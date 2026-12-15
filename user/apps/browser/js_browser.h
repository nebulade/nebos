/* Browser bindings for the embedded JavaScript engine (QuickJS via js_mu).
 *
 * The host owns the document and the UI; this layer exposes the DOM surface
 * (elements, attributes, selectors, classList/dataset/style, innerHTML,
 * timers) plus document/window/location/navigator globals, and leaves the
 * node tree operations to browser_html.c. */
#ifndef JS_BROWSER_H
#define JS_BROWSER_H

struct br_doc;

/* One synchronous HTTP exchange for fetch()/XMLHttpRequest.  `body` is a
 * malloc()ed buffer owned by the caller after the call (may be NULL). */
struct js_http_resp {
	int status;
	char ctype[64];
	char url[512];          /* final URL after redirects */
	char *body;
	unsigned int len;
};

/* Live state of an <audio>/<video> element's playback, for the media
 * properties and events. */
struct js_media_state {
	int paused;
	int ended;
	int ready;              /* metadata parsed (readyState 4) */
	int volume;             /* 0..100 */
	int muted;
	unsigned int pos_ms;
	unsigned int dur_ms;
};

struct js_browser_host {
	void (*status)(const char *msg, int error);
	void (*report)(const char *msg);
	void (*navigate)(const char *url);
	void (*changed)(void);
	/* A style update that changes only how `node` is painted (opacity,
	 * colour, background, visibility, transform), leaving layout valid.
	 * flags bit 0: rescan for lazy images; bit 1: repaint the whole page
	 * (transform changes move the box outside its old rect).  NULL falls
	 * back to changed(). */
	void (*paint_changed)(unsigned int node, int flags);
	/* Viewport-relative border box for getBoundingClientRect(); returns 0
	 * when the node has no laid-out box. */
	int (*rect)(unsigned int node, int *x, int *y, int *w, int *h);
	/* Intersection rectangle of `node` with the viewport (root == ~0u)
	 * or an element root, clipped by every overflow ancestor; margins
	 * {left,top,right,bottom} expand the root box.  node == ~0u queries
	 * the root bounds themselves.  Fills viewport-relative x/y/w/h and
	 * returns 1 when non-empty. */
	int (*visible_rect)(unsigned int node, unsigned int root,
			    const int margins[4], int *x, int *y, int *w,
			    int *h);
	/* Live form state; return 1 when the node has a control state. */
	int (*form_value)(unsigned int node, char *buf, int cap);
	int (*form_checked)(unsigned int node);
	int (*form_selected)(unsigned int node);
	int (*form_set_value)(unsigned int node, const char *value);
	int (*form_set_checked)(unsigned int node, int checked);
	int (*form_set_selected)(unsigned int node, int index);
	/* Collect a form's listed controls (input/select/textarea/button). */
	int (*form_elements)(unsigned int form, unsigned int *out, int cap);
	int (*form_submit)(unsigned int form);  /* JS submit(), no event */
	int (*form_reset)(unsigned int form);   /* JS reset(), fires reset */
	int (*click)(unsigned int node);        /* element.click() */
	/* Computed style for getComputedStyle(); return 1 when known. */
	int (*computed)(unsigned int node, const char *property, char *buf,
			int cap);
	/* fetch()/XHR: returns 0 and fills `r`, or -1 with `err` set.
	 * `headers` is extra "Name: value\r\n" lines, or NULL. */
	int (*http)(const char *method, const char *url, const char *ctype,
		    const char *body, unsigned int body_len,
		    const char *headers, struct js_http_resp *r,
		    char *err, int errcap);
	/* Module source for an absolute URL, malloc()ed and NUL-terminated
	 * (the caller frees it); NULL when it cannot be loaded. */
	char *(*load_script)(const char *url, unsigned int *len);
	/* Web Storage for this page's origin; kind 0 = local, 1 = session.
	 * With `set` the text is stored (returns 0); otherwise it is read into
	 * out (returns its length, or -1).  With neither set nor out it
	 * returns the buffer size a read needs (0 = empty, -2 = unknown). */
	int (*storage)(int kind, const char *set, char *out, int cap);
	/* Same-document #fragment change: update the page URL in place
	 * (history, address bar) without loading; 0 on success. */
	int (*set_hash)(const char *url);
	/* History API: update the current entry's URL and serialized state
	 * (replace != 0 replaces it instead of pushing a new entry), traverse
	 * by delta, and read the stack length / current entry state JSON.
	 * history_update returns 0 on success. */
	int (*history_update)(const char *url, const char *state, int replace);
	void (*history_go)(int delta);
	int (*history_length)(void);
	const char *(*history_state)(void);
	/* Browser clipboard: set stores text, get copies up to cap-1 bytes
	 * into out (or returns the length with out == NULL) and returns the
	 * stored length. */
	int (*clipboard_set)(const char *text, unsigned int len);
	int (*clipboard_get)(char *out, int cap);
	/* document.cookie: with `set` one cookie string is stored for the
	 * page (returns 0); otherwise the page's Cookie header value is read
	 * into out (returns its length).  Backed by the helpers' jar. */
	int (*cookie)(const char *set, char *out, int cap);
	/* <audio> playback (browser_audio.c).  play/load start the element's
	 * source (loading it when needed) and return 0 on success; pause
	 * pauses the active track; seek takes milliseconds; volume takes
	 * 0..100 and a -1 "unchanged" muted flag; state fills the live
	 * values.  A node that is not the active track reports idle/paused. */
	int (*media_play)(unsigned int node);
	void (*media_pause)(unsigned int node);
	void (*media_load)(unsigned int node);
	int (*media_seek)(unsigned int node, unsigned int ms);
	void (*media_volume)(unsigned int node, int vol, int muted);
	int (*media_state)(unsigned int node, struct js_media_state *out);
	void (*media_src_changed)(unsigned int node);
	/* Page scroll: the current offset in pixels and a setter for
	 * window.scrollTo/scrollBy and element.scrollIntoView. */
	int (*scroll_get)(void);
	void (*scroll_set)(int y);
	/* block: 0 nearest, 1 start, 2 center, 3 end */
	void (*scroll_into_view)(unsigned int node, int block);
	const char *page_url;   /* location.href for every script on the page */
	unsigned int width;     /* viewport size for window.inner* */
	unsigned int height;
};

/* Create a state for this document.  Returns 0 on success. */
int js_browser_start(struct br_doc *doc, const struct js_browser_host *host);
void js_browser_stop(void);

/* Run one script.  `url` is used in error messages and by location.href. */
int js_browser_run(const char *source, const char *url);

/* The <script> element node about to run (0: none); document.currentScript. */
void js_browser_set_current_script(unsigned int node);

/* Run one <script type="module">; its imports load through
 * host.load_script. */
int js_browser_run_module(const char *source, const char *url);

/* Queue a hashchange event on window (the host changed the fragment, e.g.
 * a click on <a href="#/apps">); it fires from the next tick. */
void js_browser_hashchange(void);

/* Restore the current history entry's state (JSON text, or "" for null),
 * update history.state and dispatch popstate now. */
void js_browser_history_event(const char *state);

/* The page or an inner scroll container scrolled: ask the prelude's
 * IntersectionObserver bookkeeping to re-check its targets. */
void js_browser_scroll_changed(void);

/* <script type="importmap"> body; bare module specifiers resolve
 * through it.  `base` is the page URL. */
void js_browser_importmap(const char *json, unsigned int len,
			  const char *base);

/* document.readyState; any state but "loading" also fires
 * readystatechange on document. */
void js_browser_set_ready_state(const char *state);

/* Dispatch a bubbling event (DOMContentLoaded) on document now. */
void js_browser_document_event(const char *type);

/* Dispatch a plain event (e.g. "resize") on window now. */
void js_browser_window_event(const char *type);

/* Run due setTimeout/setInterval callbacks; call once per UI loop. */
void js_browser_tick(void);

/* Dispatch a DOM event at a node.  Returns 0 when a handler called
 * preventDefault().  Bubbles to ancestors, document and window. */
int js_browser_event(unsigned int node, const char *type, int bubbles,
		     int cancelable);

/* Dispatch a mouse event (mouseover/mouseout/mouseenter/mouseleave/
 * mousemove) at a node with client coordinates and relatedTarget (a node
 * index, or -1 for null).  Returns 0 when a handler called
 * preventDefault(). */
int js_browser_mouse_event(unsigned int node, const char *type,
			   int bubbles, int related, int x, int y);

int js_browser_active(void);

#endif
