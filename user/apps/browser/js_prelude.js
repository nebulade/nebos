/* Web platform APIs for the NebOS browser, written in JavaScript on top of a
 * few C primitives (js_browser.c):
 *   __nb_http(method, url, contentType, body, headers) ->
 *       [status, ctype, finalUrl, text]
 *   __nb_storage(kind[, text])  kind 0 = localStorage, 1 = sessionStorage
 *   __nb_resolve(base, relative) -> absolute URL
 *   __nb_nodeproto              prototype shared by every DOM node wrapper
 * It runs once per page state, before the page's scripts; the primitives are
 * removed from the global object afterwards.  Embedded by js_prelude.S. */
(function (g) {
"use strict";
var http = g.__nb_http, storage = g.__nb_storage, resolve = g.__nb_resolve;
var visrect = g.__nb_visrect, nbHistory = g.__nb_history;
var nbClipboard = g.__nb_clipboard;
var nodeproto = g.__nb_nodeproto;
delete g.__nb_http; delete g.__nb_storage; delete g.__nb_resolve;
delete g.__nb_visrect; delete g.__nb_history; delete g.__nb_clipboard;
delete g.__nb_nodeproto;
var hasOwn = Object.prototype.hasOwnProperty;

function def(name, value) {
	Object.defineProperty(g, name, { value: value, writable: true,
		configurable: true, enumerable: false });
}

/* ---- console, timers, misc globals ---- */
var con = g.console, rawlog = con.log;
/* Errors print with their stack (Vue reports caught errors this way). */
function fmt(a) {
	if (a instanceof Error)
		return a.name + ": " + a.message + (a.stack ? "\n" + a.stack : "");
	if (a !== null && typeof a === "object" && !(typeof a.nodeType === "number")) {
		try { return JSON.stringify(a); } catch (e) { return String(a); }
	}
	return a;
}
function logger(prefix) {
	return function () {
		var args = Array.prototype.map.call(arguments, fmt);
		if (prefix) args.unshift(prefix);
		rawlog.apply(con, args);
	};
}
con.log = logger("");
con.info = logger("");
con.debug = logger("");
con.dir = logger("");
con.warn = logger("[warn]");
con.error = logger("[error]");
con.trace = logger("[trace]");
["group", "groupCollapsed", "groupEnd", "time", "timeEnd", "timeLog",
 "table", "count", "countReset", "clear"].forEach(function (k) {
	if (!con[k]) con[k] = function () {};
});
con.assert = function (c) {
	if (!c) con.log.apply(con, ["Assertion failed:"].concat(
		Array.prototype.slice.call(arguments, 1)));
};
def("self", g); def("top", g); def("parent", g); def("frames", g);
def("isSecureContext", true);
def("origin", g.location.origin);
/* The engine's own Promise, captured before any page script runs: core-js
 * (heise's consent script) installs a Promise polyfill that schedules its
 * reactions through queueMicrotask, and a queueMicrotask built on the
 * replaced global Promise would call back into the polyfill forever. */
var NativePromise = Promise;
def("queueMicrotask", function (f) { NativePromise.resolve().then(f); });
/* Present so core-js keeps the native Promise (it polyfills browsers that
 * lack unhandled-rejection events). */
class PromiseRejectionEvent {
	constructor(type, init) {
		this.type = type;
		this.promise = init && init.promise;
		this.reason = init && init.reason;
	}
}
def("PromiseRejectionEvent", PromiseRejectionEvent);
def("requestIdleCallback", function (f) {
	return setTimeout(function () {
		f({ didTimeout: false, timeRemaining: function () { return 10; } });
	}, 1);
});
def("cancelIdleCallback", function (id) { clearTimeout(id); });
def("structuredClone", function (v) {
	return v === undefined ? v : JSON.parse(JSON.stringify(v));
});

class DOMException extends Error {
	constructor(message, name) {
		super(message === undefined ? "" : message);
		this.name = name === undefined ? "Error" : name;
	}
}
def("DOMException", DOMException);

/* ---- base64 ---- */
var B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
def("btoa", function (s) {
	s = String(s);
	var out = "", i;
	for (i = 0; i < s.length; i += 3) {
		var a = s.charCodeAt(i), b = s.charCodeAt(i + 1),
		    c = s.charCodeAt(i + 2);
		if (a > 255 || b > 255 || c > 255)
			throw new DOMException("Invalid character",
					       "InvalidCharacterError");
		var n = (a << 16) | ((b || 0) << 8) | (c || 0);
		out += B64[n >> 18 & 63] + B64[n >> 12 & 63] +
			(i + 1 < s.length ? B64[n >> 6 & 63] : "=") +
			(i + 2 < s.length ? B64[n & 63] : "=");
	}
	return out;
});
def("atob", function (s) {
	s = String(s).replace(/[\s=]/g, "");
	var out = "", bits = 0, acc = 0, i;
	for (i = 0; i < s.length; i++) {
		var v = B64.indexOf(s[i]);
		if (v < 0)
			throw new DOMException("Invalid character",
					       "InvalidCharacterError");
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += String.fromCharCode((acc >> bits) & 255);
		}
	}
	return out;
});

/* ---- text encoding ---- */
function utf8(s) {
	var out = [], i;
	s = String(s);
	for (i = 0; i < s.length; i++) {
		var c = s.charCodeAt(i);
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.length) {
			var d = s.charCodeAt(i + 1);
			if (d >= 0xdc00 && d < 0xe000) {
				c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00);
				i++;
			}
		}
		if (c < 0x80) out.push(c);
		else if (c < 0x800) out.push(0xc0 | c >> 6, 0x80 | c & 63);
		else if (c < 0x10000)
			out.push(0xe0 | c >> 12, 0x80 | c >> 6 & 63, 0x80 | c & 63);
		else
			out.push(0xf0 | c >> 18, 0x80 | c >> 12 & 63,
				 0x80 | c >> 6 & 63, 0x80 | c & 63);
	}
	return new Uint8Array(out);
}
function bytesOf(b) {
	if (b instanceof ArrayBuffer) return new Uint8Array(b);
	if (ArrayBuffer.isView(b))
		return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
	if (typeof Blob !== "undefined" && b instanceof Blob)
		return blobToBytes(b._chunks);
	return utf8(b);
}
function unutf8(u) {
	var s = "", i = 0;
	while (i < u.length) {
		var c = u[i++];
		if (c >= 0xf0 && i + 2 < u.length + 0) {
			c = ((c & 7) << 18) | ((u[i++] & 63) << 12) |
			    ((u[i++] & 63) << 6) | (u[i++] & 63);
		} else if (c >= 0xe0) {
			c = ((c & 15) << 12) | ((u[i++] & 63) << 6) | (u[i++] & 63);
		} else if (c >= 0xc0) {
			c = ((c & 31) << 6) | (u[i++] & 63);
		}
		s += String.fromCodePoint(c);
	}
	return s;
}
class TextEncoder {
	get encoding() { return "utf-8"; }
	encode(s) { return utf8(s === undefined ? "" : s); }
}
/* UTF-16 (LE/BE) for TextDecoder.  Monaco's line renderer stores the
 * markup in a Uint16Array and decodes it with new TextDecoder('UTF-16LE'):
 * decoding those bytes as UTF-8 stops at the first NUL, so innerHTML got
 * one character ("<") and no line nodes at all. */
function unutf16(u, n, be, strip_bom) {
	var units = new Uint16Array(n >> 1), k = 0, s = "", i, c, j;

	for (i = 0; i + 1 < n; i += 2) {
		c = be ? ((u[i] << 8) | u[i + 1]) : (u[i] | (u[i + 1] << 8));
		if (strip_bom && k === 0 && c === 0xFEFF)
			continue;
		units[k++] = c;
	}
	for (i = 0; i < k; i += 4096) {
		j = Math.min(k, i + 4096);
		s += String.fromCharCode.apply(null, units.subarray(i, j));
	}
	return s;
}
class TextDecoder {
	constructor(label, opt) {
		var l = String(label === undefined ? "utf-8" : label)
			.trim().toLowerCase().replace(/[_\s]/g, "-");
		if (l === "utf-16be" || l === "unicodefffe" ||
		    l === "unicodebigunmarked")
			this.encoding = "utf-16be";
		else if (l === "utf-16le" || l === "utf-16" ||
			 l === "utf16le" || l === "unicode" ||
			 l === "ucs-2" || l === "csunicode" ||
			 l === "iso-10646-ucs-2" || l === "unicodefeff")
			this.encoding = "utf-16le";
		else
			this.encoding = "utf-8";
		this.fatal = !!(opt && opt.fatal);
		this.ignoreBOM = !!(opt && opt.ignoreBOM);
		this._pend = null;
		this._first = true;
	}
	/* {stream: true} keeps an incomplete trailing UTF-8 sequence (or the
	 * odd byte of a UTF-16 code unit) for the next call, so chunked
	 * input (streams) is not mangled. */
	decode(b, opt) {
		var u = b ? bytesOf(b) : new Uint8Array(0), k, n, lead, need;

		if (this._pend) {
			var m = new Uint8Array(this._pend.length + u.length);
			m.set(this._pend);
			m.set(u, this._pend.length);
			u = m;
			this._pend = null;
		}
		if (this.encoding !== "utf-8") {
			var be = this.encoding === "utf-16be";
			var strip = this._first && !this.ignoreBOM;

			n = u.length & ~1;
			/* An odd trailing byte without {stream:true} is dropped;
			 * with it, the next call supplies its partner. */
			if ((u.length & 1) && opt && opt.stream)
				this._pend = u.slice(n);
			if (n)
				this._first = false;
			return n ? unutf16(u, n, be, strip) : "";
		}
		this._first = false;
		if (opt && opt.stream) {
			n = u.length;
			for (k = 1; k <= 3 && k <= n; k++) {
				lead = u[n - k];
				if ((lead & 0xC0) === 0x80) continue;
				need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
				if (need > k) {
					this._pend = u.slice(n - k);
					u = u.subarray(0, n - k);
				}
				break;
			}
		}
		return u.length ? unutf8(u) : "";
	}
}
def("TextEncoder", TextEncoder);
def("TextDecoder", TextDecoder);

/* ---- URLSearchParams / URL ---- */
function qenc(s) {
	return encodeURIComponent(s).replace(/%20/g, "+").replace(/[!'()~]/g,
		function (c) {
			return "%" + c.charCodeAt(0).toString(16).toUpperCase();
		});
}
function qdec(s) {
	s = s.replace(/\+/g, " ");
	try { return decodeURIComponent(s); } catch (e) { return s; }
}
class URLSearchParams {
	constructor(init) {
		this._l = [];
		this._url = null;
		if (init == null) return;
		if (init instanceof URLSearchParams) {
			this._l = init._l.map(function (p) { return [p[0], p[1]]; });
			return;
		}
		if (typeof init === "object" || typeof init === "function") {
			if (typeof init[Symbol.iterator] === "function") {
				for (var p of init)
					this._l.push([String(p[0]), String(p[1])]);
			} else {
				for (var k of Object.keys(init))
					this._l.push([k, String(init[k])]);
			}
			return;
		}
		this._parse(String(init));
	}
	_parse(s) {
		this._l = [];
		if (s[0] === "?") s = s.slice(1);
		for (var part of s.split("&")) {
			if (!part) continue;
			var i = part.indexOf("=");
			this._l.push(i < 0 ? [qdec(part), ""] :
				[qdec(part.slice(0, i)), qdec(part.slice(i + 1))]);
		}
	}
	_upd() {
		if (this._url) {
			var s = this.toString();
			this._url._search = s ? "?" + s : "";
		}
	}
	append(k, v) { this._l.push([String(k), String(v)]); this._upd(); }
	delete(k) {
		k = String(k);
		this._l = this._l.filter(function (p) { return p[0] !== k; });
		this._upd();
	}
	get(k) {
		k = String(k);
		for (var p of this._l) if (p[0] === k) return p[1];
		return null;
	}
	getAll(k) {
		k = String(k);
		return this._l.filter(function (p) { return p[0] === k; })
			.map(function (p) { return p[1]; });
	}
	has(k) { return this.get(k) !== null; }
	set(k, v) {
		k = String(k); v = String(v);
		var found = false;
		this._l = this._l.filter(function (p) {
			if (p[0] !== k) return true;
			if (found) return false;
			found = true;
			p[1] = v;
			return true;
		});
		if (!found) this._l.push([k, v]);
		this._upd();
	}
	sort() {
		this._l.sort(function (a, b) {
			return a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0;
		});
		this._upd();
	}
	forEach(f, t) { for (var p of this._l.slice()) f.call(t, p[1], p[0], this); }
	keys() { return this._l.map(function (p) { return p[0]; })[Symbol.iterator](); }
	values() { return this._l.map(function (p) { return p[1]; })[Symbol.iterator](); }
	entries() { return this._l.map(function (p) { return [p[0], p[1]]; })[Symbol.iterator](); }
	[Symbol.iterator]() { return this.entries(); }
	get size() { return this._l.length; }
	toString() {
		return this._l.map(function (p) {
			return qenc(p[0]) + "=" + qenc(p[1]);
		}).join("&");
	}
}
def("URLSearchParams", URLSearchParams);

var URL_RE = /^([a-zA-Z][a-zA-Z0-9+.\-]*:)(\/\/([^\/?#]*))?([^?#]*)(\?[^#]*)?(#.*)?$/;
class URL {
	constructor(url, base) {
		url = String(url).trim();
		if (!/^[a-zA-Z][a-zA-Z0-9+.\-]*:/.test(url)) {
			if (base === undefined)
				throw new TypeError("Invalid URL: " + url);
			base = new URL(String(base)).href;
			url = resolve(base, url);
		}
		this._parse(url);
	}
	_parse(u) {
		var m = URL_RE.exec(u);
		if (!m) throw new TypeError("Invalid URL: " + u);
		this._protocol = m[1].toLowerCase();
		var auth = m[3] || "", at = auth.lastIndexOf("@");
		this._user = "";
		this._pass = "";
		if (at >= 0) {
			var ui = auth.slice(0, at), c = ui.indexOf(":");
			auth = auth.slice(at + 1);
			this._user = c < 0 ? ui : ui.slice(0, c);
			this._pass = c < 0 ? "" : ui.slice(c + 1);
		}
		var pm = /^(\[[^\]]*\]|[^:]*)(?::(\d*))?$/.exec(auth);
		this._hostname = (pm ? pm[1] : auth).toLowerCase();
		this._port = (pm && pm[2]) || "";
		if ((this._protocol === "https:" && this._port === "443") ||
		    (this._protocol === "http:" && this._port === "80"))
			this._port = "";
		this._special = m[2] !== undefined;
		this._pathname = m[4] || (this._special ? "/" : "");
		this._search = m[5] && m[5].length > 1 ? m[5] : "";
		this._hash = m[6] && m[6].length > 1 ? m[6] : "";
		if (this._sp) this._sp._parse(this._search);
	}
	get protocol() { return this._protocol; }
	set protocol(v) {
		v = String(v);
		this._protocol = (v.endsWith(":") ? v : v + ":").toLowerCase();
	}
	get username() { return this._user; }
	set username(v) { this._user = String(v); }
	get password() { return this._pass; }
	set password(v) { this._pass = String(v); }
	get hostname() { return this._hostname; }
	set hostname(v) { this._hostname = String(v).toLowerCase(); }
	get port() { return this._port; }
	set port(v) { this._port = String(v); }
	get host() { return this._hostname + (this._port ? ":" + this._port : ""); }
	set host(v) {
		var m = /^(\[[^\]]*\]|[^:]*)(?::(\d*))?$/.exec(String(v));
		if (m) { this._hostname = m[1].toLowerCase(); this._port = m[2] || ""; }
	}
	get pathname() { return this._pathname; }
	set pathname(v) {
		v = String(v);
		this._pathname = this._special && v[0] !== "/" ? "/" + v : v;
	}
	get search() { return this._search; }
	set search(v) {
		v = String(v);
		if (v && v[0] !== "?") v = "?" + v;
		this._search = v === "?" ? "" : v;
		if (this._sp) this._sp._parse(this._search);
	}
	get hash() { return this._hash; }
	set hash(v) {
		v = String(v);
		if (v && v[0] !== "#") v = "#" + v;
		this._hash = v === "#" ? "" : v;
	}
	get origin() {
		return this._special && this._protocol !== "file:" ?
			this._protocol + "//" + this.host : "null";
	}
	get href() {
		var a = this._user ? this._user +
			(this._pass ? ":" + this._pass : "") + "@" : "";
		return this._protocol + (this._special ? "//" + a + this.host : "") +
			this._pathname + this._search + this._hash;
	}
	set href(v) { this._parse(String(v)); }
	get searchParams() {
		if (!this._sp) {
			this._sp = new URLSearchParams(this._search);
			this._sp._url = this;
		}
		return this._sp;
	}
	toString() { return this.href; }
	toJSON() { return this.href; }
	static canParse(u, b) {
		try { new URL(u, b); return true; } catch (e) { return false; }
	}
	static parse(u, b) {
		try { return new URL(u, b); } catch (e) { return null; }
	}
	static createObjectURL() { return "blob:nebos/" + Date.now(); }
	static revokeObjectURL() {}
}
def("URL", URL);
def("webkitURL", URL);

/* ---- Headers / Blob / FormData / Request / Response ---- */
class Headers {
	constructor(init) {
		this._m = new Map();
		if (!init) return;
		if (init instanceof Headers)
			init.forEach((v, k) => this.append(k, v));
		else if (typeof init[Symbol.iterator] === "function")
			for (var p of init) this.append(p[0], p[1]);
		else
			for (var k of Object.keys(init)) this.append(k, init[k]);
	}
	append(k, v) {
		k = String(k).toLowerCase();
		var o = this._m.get(k);
		this._m.set(k, o !== undefined ? o + ", " + v : String(v));
	}
	set(k, v) { this._m.set(String(k).toLowerCase(), String(v)); }
	get(k) {
		var v = this._m.get(String(k).toLowerCase());
		return v === undefined ? null : v;
	}
	has(k) { return this._m.has(String(k).toLowerCase()); }
	delete(k) { this._m.delete(String(k).toLowerCase()); }
	forEach(f, t) { for (var [k, v] of this._m) f.call(t, v, k, this); }
	keys() { return this._m.keys(); }
	values() { return this._m.values(); }
	entries() { return this._m.entries(); }
	[Symbol.iterator]() { return this._m.entries(); }
}
def("Headers", Headers);

function blobChunks(p) {
	if (p instanceof Blob) return p._chunks;
	if (p instanceof ArrayBuffer || ArrayBuffer.isView(p)) {
		var src = p instanceof ArrayBuffer ? new Uint8Array(p) :
			new Uint8Array(p.buffer, p.byteOffset, p.byteLength);
		if (!src.byteLength) return [];
		var copy = new Uint8Array(src.byteLength);
		copy.set(src);
		return [copy];
	}
	var s = String(p);
	return s ? [utf8(s)] : [];
}
function blobSize(chunks) {
	var n = 0, i;
	for (i = 0; i < chunks.length; i++)
		n += chunks[i].byteLength;
	return n;
}
function blobToBytes(chunks) {
	var out = new Uint8Array(blobSize(chunks)), off = 0, i;
	for (i = 0; i < chunks.length; i++) {
		out.set(chunks[i], off);
		off += chunks[i].byteLength;
	}
	return out;
}
function blobText(chunks) {
	if (!chunks.length) return "";
	if (chunks.length === 1) return unutf8(chunks[0]);
	return unutf8(blobToBytes(chunks));
}
function partText(p) {
	if (typeof p === "string") return p;
	if (p instanceof Blob) return blobText(p._chunks);
	if (p instanceof ArrayBuffer || ArrayBuffer.isView(p))
		return unutf8(bytesOf(p));
	return String(p);
}
class Blob {
	constructor(parts, opts) {
		this._chunks = [];
		var a = parts || [], i, j, cs;
		for (i = 0; i < a.length; i++) {
			cs = blobChunks(a[i]);
			for (j = 0; j < cs.length; j++)
				if (cs[j].byteLength) this._chunks.push(cs[j]);
		}
		this.type = (opts && opts.type) || "";
	}
	get size() { return blobSize(this._chunks); }
	text() { return Promise.resolve(blobText(this._chunks)); }
	arrayBuffer() {
		var b = blobToBytes(this._chunks);
		return Promise.resolve(b.buffer);
	}
	slice(a, b, t) {
		var n = blobSize(this._chunks), start, end, out = new Blob([], { type: t }),
		    off = 0, i, c, s, e;
		start = a === undefined ? 0 : Number(a);
		end = b === undefined ? n : Number(b);
		if (isNaN(start)) start = 0;
		if (isNaN(end)) end = 0;
		if (start < 0) start = Math.max(n + start, 0); else start = Math.min(start, n);
		if (end < 0) end = Math.max(n + end, 0); else end = Math.min(end, n);
		if (end <= start) return out;
		for (i = 0; i < this._chunks.length; i++) {
			c = this._chunks[i];
			s = Math.max(0, start - off);
			e = Math.min(c.byteLength, end - off);
			if (e > s)
				out._chunks.push(new Uint8Array(c.buffer,
					c.byteOffset + s, e - s));
			off += c.byteLength;
			if (off >= end) break;
		}
		return out;
	}
}
class File extends Blob {
	constructor(parts, name, opts) {
		super(parts, opts);
		this.name = String(name);
		this.lastModified = (opts && opts.lastModified) || Date.now();
		this.webkitRelativePath = "";
	}
}
def("Blob", Blob);
def("File", File);

/* FileReader for the Blob/File above.  Tidal builds a pool of MD5 hashers
 * with FileReader at module load; localForage and JSZip use it for blobs. */
class FileReader {
	constructor() {
		this.result = null;
		this.error = null;
		this.readyState = 0;
		this.onload = this.onerror = this.onloadend = this.onabort = null;
		this._l = {};
	}
	_read(blob, kind) {
		var self = this;
		this.readyState = 1;
		Promise.resolve().then(function () {
			if (kind === "text")
				return typeof blob.text === "function" ?
					blob.text() : String(blob);
			if (typeof blob.arrayBuffer !== "function")
				throw new DOMException("Cannot read this blob",
						       "NotReadableError");
			return blob.arrayBuffer();
		}).then(function (r) {
			if (self.readyState === 0) return;
			if (kind === "text") {
				self.result = r;
			} else {
				var b = new Uint8Array(r), s = "", i;
				for (i = 0; i < b.length; i++)
					s += String.fromCharCode(b[i]);
				self.result = kind === "binary" ? s :
					"data:" + (blob.type ||
						"application/octet-stream") +
					";base64," + btoa(s);
			}
			self.readyState = 2;
			self._fire("load");
			self._fire("loadend");
		}, function (e) {
			if (self.readyState === 0) return;
			self.error = e;
			self.readyState = 2;
			self._fire("error");
			self._fire("loadend");
		});
	}
	readAsArrayBuffer(blob) { this._read(blob, "arraybuffer"); }
	readAsBinaryString(blob) { this._read(blob, "binary"); }
	readAsText(blob) { this._read(blob, "text"); }
	readAsDataURL(blob) { this._read(blob, "dataurl"); }
	abort() {
		this.readyState = 0;
		this.result = null;
		this._fire("abort");
		this._fire("loadend");
	}
	_fire(t) {
		var e = new g.Event(t);
		e.target = this;
		if (typeof this["on" + t] === "function") this["on" + t](e);
		(this._l[t] || []).forEach(function (f) { f.call(this, e); }, this);
	}
	addEventListener(t, f) {
		(this._l[t] = this._l[t] || []).push(f);
	}
	removeEventListener(t, f) {
		this._l[t] = (this._l[t] || []).filter(function (x) { return x !== f; });
	}
	dispatchEvent() { return true; }
}
FileReader.EMPTY = 0;
FileReader.LOADING = 1;
FileReader.DONE = 2;
def("FileReader", FileReader);

class FormData {
	constructor() { this._l = []; }
	append(k, v) { this._l.push([String(k), v]); }
	set(k, v) { this.delete(k); this.append(k, v); }
	get(k) {
		for (var p of this._l) if (p[0] === k) return p[1];
		return null;
	}
	getAll(k) {
		return this._l.filter(function (p) { return p[0] === k; })
			.map(function (p) { return p[1]; });
	}
	has(k) { return this.get(k) !== null; }
	delete(k) { this._l = this._l.filter(function (p) { return p[0] !== k; }); }
	forEach(f, t) { for (var p of this._l) f.call(t, p[1], p[0], this); }
	entries() { return this._l.map(function (p) { return [p[0], p[1]]; })[Symbol.iterator](); }
	keys() { return this._l.map(function (p) { return p[0]; })[Symbol.iterator](); }
	values() { return this._l.map(function (p) { return p[1]; })[Symbol.iterator](); }
	[Symbol.iterator]() { return this.entries(); }
}
def("FormData", FormData);

class AbortSignal {
	constructor() {
		this.aborted = false;
		this.reason = undefined;
		this.onabort = null;
		this._l = [];
	}
	addEventListener(t, f) { if (t === "abort") this._l.push(f); }
	removeEventListener(t, f) { this._l = this._l.filter(function (x) { return x !== f; }); }
	throwIfAborted() { if (this.aborted) throw this.reason; }
	static abort(r) { var c = new AbortController(); c.abort(r); return c.signal; }
	static timeout(ms) {
		var c = new AbortController();
		setTimeout(function () {
			c.abort(new DOMException("signal timed out", "TimeoutError"));
		}, ms);
		return c.signal;
	}
}
class AbortController {
	constructor() { this.signal = new AbortSignal(); }
	abort(r) {
		var s = this.signal, ev;
		if (s.aborted) return;
		s.aborted = true;
		s.reason = r === undefined ?
			new DOMException("signal is aborted without reason",
					 "AbortError") : r;
		ev = { type: "abort", target: s };
		if (typeof s.onabort === "function") s.onabort(ev);
		s._l.forEach(function (f) { f(ev); });
	}
}
def("AbortSignal", AbortSignal);
def("AbortController", AbortController);

class Request {
	constructor(input, init) {
		init = init || {};
		if (input instanceof Request) {
			this.url = input.url;
			this.method = input.method;
			this.headers = new Headers(input.headers);
			this.body = input.body;
			this.signal = input.signal;
		} else {
			this.url = new URL(String(input), g.location.href).href;
			this.method = "GET";
			this.headers = new Headers();
			this.body = null;
			this.signal = null;
		}
		if (init.method) this.method = String(init.method).toUpperCase();
		if (init.headers) this.headers = new Headers(init.headers);
		if (init.body !== undefined) this.body = init.body;
		if (init.signal) this.signal = init.signal;
		this.credentials = init.credentials || "same-origin";
		this.mode = init.mode || "cors";
	}
	clone() { return new Request(this); }
}
def("Request", Request);

class Response {
	constructor(body, init) {
		init = init || {};
		this._b = body == null ? "" : partText(body);
		this.status = init.status === undefined ? 200 : init.status;
		this.statusText = init.statusText || "";
		this.headers = init.headers instanceof Headers ? init.headers :
			new Headers(init.headers);
		this.ok = this.status >= 200 && this.status < 300;
		this.url = init.url || "";
		this.redirected = !!init.redirected;
		this.type = "basic";
		this.bodyUsed = false;
		if (body == null) this._null = true;
	}
	text() { this.bodyUsed = true; return Promise.resolve(this._b); }
	json() {
		this.bodyUsed = true;
		try { return Promise.resolve(JSON.parse(this._b)); }
		catch (e) { return Promise.reject(e); }
	}
	blob() {
		this.bodyUsed = true;
		return Promise.resolve(new Blob([this._b],
			{ type: this.headers.get("content-type") || "" }));
	}
	arrayBuffer() { this.bodyUsed = true; return Promise.resolve(utf8(this._b).buffer); }
	formData() { return Promise.reject(new TypeError("formData() is not supported")); }
	clone() {
		return new Response(this._b, { status: this.status,
			statusText: this.statusText, url: this.url,
			headers: new Headers(this.headers) });
	}
	static json(data, init) {
		var h = new Headers(init && init.headers);
		h.set("content-type", "application/json");
		return new Response(JSON.stringify(data),
			Object.assign({}, init, { headers: h }));
	}
	static error() { return new Response(null, { status: 0 }); }
	static redirect(url, status) {
		return new Response(null, { status: status || 302,
			headers: { location: String(url) } });
	}
}
def("Response", Response);

var STATUS_TEXT = { 200: "OK", 201: "Created", 204: "No Content",
	301: "Moved Permanently", 302: "Found", 303: "See Other",
	304: "Not Modified", 400: "Bad Request", 401: "Unauthorized",
	403: "Forbidden", 404: "Not Found", 409: "Conflict", 410: "Gone",
	500: "Internal Server Error", 502: "Bad Gateway",
	503: "Service Unavailable" };

/* One synchronous request through the browser's fetch helpers. */
function send(method, url, headers, body) {
	var ct = headers.get("content-type");
	if (body instanceof URLSearchParams) {
		if (!ct) ct = "application/x-www-form-urlencoded;charset=UTF-8";
		body = body.toString();
	} else if (body instanceof FormData) {
		var sp = new URLSearchParams();
		body.forEach(function (v, k) {
			sp.append(k, typeof v === "string" ? v : "");
		});
		body = sp.toString();
		ct = "application/x-www-form-urlencoded;charset=UTF-8";
	} else if (body instanceof Blob) {
		if (!ct) ct = body.type;
		body = blobText(body._chunks);
	} else if (body != null && typeof body !== "string") {
		body = partText(body);
	} else if (typeof body === "string" && !ct) {
		ct = "text/plain;charset=UTF-8";
	}
	if (method === "GET" || method === "HEAD") body = null;
	var hdr = "", skip = {
		"accept-encoding": 1, "connection": 1, "content-length": 1,
		"content-type": 1, "host": 1, "transfer-encoding": 1
	};
	headers.forEach(function (v, k) {
		if (skip[k] || /[\r\n]/.test(v)) return;
		hdr += k + ": " + v + "\r\n";
	});
	/* Fetch adds these itself; the host's HTTP client sends only what we
	 * give it.  Tidal's cross-origin auth POST answers 403 without an
	 * Origin, and its API checks the Referer. */
	if (g.location && /^https?:/.test(g.location.protocol)) {
		var ru = new URL(url, g.location.href);
		if (ru.origin !== g.location.origin)
			hdr += "Origin: " + g.location.origin + "\r\n";
		hdr += "Referer: " + g.location.href + "\r\n";
	}
	var r = http(method, url, ct || "", body == null ? "" : body, hdr);
	var h = new Headers();
	if (r[1]) h.set("content-type", r[1]);
	return { status: r[0], headers: h, url: r[2] || url, text: r[3] };
}

def("fetch", function (input, init) {
	return new Promise(function (res, rej) {
		var req, out;
		try {
			req = new Request(input, init);
		} catch (e) {
			rej(e);
			return;
		}
		if (req.signal && req.signal.aborted) {
			rej(req.signal.reason);
			return;
		}
		try {
			out = send(req.method, req.url, req.headers, req.body);
		} catch (e) {
			rej(new TypeError("Failed to fetch"));
			return;
		}
		res(new Response(out.text, { status: out.status,
			statusText: STATUS_TEXT[out.status] || "",
			headers: out.headers, url: out.url,
			redirected: out.url !== req.url }));
	});
});

/* XMLHttpRequest on the same synchronous path; events fire asynchronously
 * (from a timer) so the caller can finish wiring its handlers. */
class XMLHttpRequest {
	constructor() {
		this.readyState = 0;
		this.status = 0;
		this.statusText = "";
		this.responseText = "";
		this.response = "";
		this.responseType = "";
		this.responseURL = "";
		this.timeout = 0;
		this.withCredentials = false;
		this._h = new Headers();
		this._rh = new Headers();
		this._l = {};
		this.upload = { addEventListener: function () {} };
	}
	open(method, url) {
		this._m = String(method).toUpperCase();
		this._u = new URL(String(url), g.location.href).href;
		this.readyState = 1;
	}
	setRequestHeader(k, v) { this._h.append(k, v); }
	getResponseHeader(k) { return this._rh.get(k); }
	getAllResponseHeaders() {
		var s = "";
		this._rh.forEach(function (v, k) { s += k + ": " + v + "\r\n"; });
		return s;
	}
	overrideMimeType() {}
	addEventListener(t, f) { (this._l[t] = this._l[t] || []).push(f); }
	removeEventListener(t, f) {
		if (this._l[t]) this._l[t] = this._l[t].filter(function (x) { return x !== f; });
	}
	_fire(t) {
		var ev = { type: t, target: this, currentTarget: this,
			   lengthComputable: false, loaded: 0, total: 0 };
		if (typeof this["on" + t] === "function") this["on" + t](ev);
		(this._l[t] || []).slice().forEach((f) => f.call(this, ev));
	}
	abort() { this._aborted = true; }
	send(body) {
		var self = this, out, err = false;
		try {
			out = send(this._m, this._u, this._h, body);
		} catch (e) {
			/* Like a browser's console network error: the page
			 * only sees status 0, so say why. */
			con.error("XMLHttpRequest " + this._m + " " + this._u +
				  ": " + (e && e.message));
			err = true;
		}
		setTimeout(function () {
			if (self._aborted) return;
			if (err) {
				self.readyState = 4;
				self._fire("readystatechange");
				self._fire("error");
				self._fire("loadend");
				return;
			}
			self.status = out.status;
			self.statusText = STATUS_TEXT[out.status] || "";
			self._rh = out.headers;
			self.responseURL = out.url;
			self.responseText = out.text;
			if (self.responseType === "json") {
				try { self.response = JSON.parse(out.text); }
				catch (e) { self.response = null; }
			} else {
				self.response = out.text;
			}
			self.readyState = 4;
			self._fire("readystatechange");
			self._fire("load");
			self._fire("loadend");
		}, 0);
	}
}
XMLHttpRequest.UNSENT = 0;
XMLHttpRequest.OPENED = 1;
XMLHttpRequest.HEADERS_RECEIVED = 2;
XMLHttpRequest.LOADING = 3;
XMLHttpRequest.DONE = 4;
def("XMLHttpRequest", XMLHttpRequest);

/* ---- Web Storage, persisted by the host per origin ---- */
function makeStorage(kind) {
	var data = {};
	try {
		var t = storage(kind);
		if (t) data = JSON.parse(t) || {};
	} catch (e) {
		data = {};
	}
	function save() { storage(kind, JSON.stringify(data)); }
	var api = {
		getItem: function (k) {
			k = String(k);
			return hasOwn.call(data, k) ? data[k] : null;
		},
		setItem: function (k, v) { data[String(k)] = String(v); save(); },
		removeItem: function (k) { delete data[String(k)]; save(); },
		clear: function () { data = {}; save(); },
		key: function (i) {
			var k = Object.keys(data);
			return i < k.length ? k[i] : null;
		}
	};
	return new Proxy({}, {
		get: function (t, k) {
			if (typeof k === "symbol") return undefined;
			if (k === "length") return Object.keys(data).length;
			if (hasOwn.call(api, k)) return api[k];
			return hasOwn.call(data, k) ? data[k] : undefined;
		},
		set: function (t, k, v) {
			if (typeof k === "symbol") return true;
			data[k] = String(v);
			save();
			return true;
		},
		has: function (t, k) {
			return typeof k === "string" &&
				(k === "length" || hasOwn.call(api, k) || hasOwn.call(data, k));
		},
		deleteProperty: function (t, k) {
			if (typeof k === "string" && hasOwn.call(data, k)) {
				delete data[k];
				save();
			}
			return true;
		},
		ownKeys: function () { return Object.keys(data); },
		getOwnPropertyDescriptor: function (t, k) {
			if (typeof k === "string" && hasOwn.call(data, k))
				return { value: data[k], writable: true,
					 enumerable: true, configurable: true };
			return undefined;
		}
	});
}
def("localStorage", makeStorage(0));
def("sessionStorage", makeStorage(1));

/* ---- crypto ---- */
var K256 = [
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
	0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2];
function sha256(msg) {
	var h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
		 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19];
	var len = msg.length, n = ((len + 9 + 63) >> 6) << 6;
	var b = new Uint8Array(n), w = new Array(64), i, j;
	b.set(msg);
	b[len] = 0x80;
	b[n - 4] = (len * 8) >>> 24;
	b[n - 3] = (len * 8) >>> 16 & 255;
	b[n - 2] = (len * 8) >>> 8 & 255;
	b[n - 1] = (len * 8) & 255;
	b[n - 5] = Math.floor(len / 0x20000000) & 255;
	function rotr(x, r) { return (x >>> r) | (x << (32 - r)); }
	for (i = 0; i < n; i += 64) {
		for (j = 0; j < 16; j++)
			w[j] = (b[i + 4 * j] << 24) | (b[i + 4 * j + 1] << 16) |
			       (b[i + 4 * j + 2] << 8) | b[i + 4 * j + 3];
		for (j = 16; j < 64; j++) {
			var s0 = rotr(w[j - 15], 7) ^ rotr(w[j - 15], 18) ^ (w[j - 15] >>> 3);
			var s1 = rotr(w[j - 2], 17) ^ rotr(w[j - 2], 19) ^ (w[j - 2] >>> 10);
			w[j] = (w[j - 16] + s0 + w[j - 7] + s1) | 0;
		}
		var a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5],
		    gg = h[6], hh = h[7];
		for (j = 0; j < 64; j++) {
			var S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
			var ch = (e & f) ^ (~e & gg);
			var t1 = (hh + S1 + ch + K256[j] + w[j]) | 0;
			var S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
			var mj = (a & bb) ^ (a & c) ^ (bb & c);
			var t2 = (S0 + mj) | 0;
			hh = gg; gg = f; f = e; e = (d + t1) | 0;
			d = c; c = bb; bb = a; a = (t1 + t2) | 0;
		}
		h[0] = (h[0] + a) | 0; h[1] = (h[1] + bb) | 0;
		h[2] = (h[2] + c) | 0; h[3] = (h[3] + d) | 0;
		h[4] = (h[4] + e) | 0; h[5] = (h[5] + f) | 0;
		h[6] = (h[6] + gg) | 0; h[7] = (h[7] + hh) | 0;
	}
	var out = new Uint8Array(32);
	for (i = 0; i < 8; i++) {
		out[4 * i] = h[i] >>> 24;
		out[4 * i + 1] = h[i] >>> 16 & 255;
		out[4 * i + 2] = h[i] >>> 8 & 255;
		out[4 * i + 3] = h[i] & 255;
	}
	return out;
}
/* The entropy is weak (Math.random seeded from the clock, stirred with the
 * millisecond timer), like the TLS DRBG; fine for PKCE nonces on a hobby
 * OS, not for long-term keys. */
var rngState = sha256(utf8(String(Date.now()) + ":" + Math.random() + ":" +
			   g.performance.now()));
var rngPos = 0;
function randomByte() {
	if (rngPos >= 32) {
		var seed = new Uint8Array(40);
		seed.set(rngState);
		var t = g.performance.now() * 1000 + Math.random() * 4294967296;
		for (var i = 0; i < 8; i++)
			seed[32 + i] = Math.floor(t / Math.pow(256, i)) & 255;
		rngState = sha256(seed);
		rngPos = 0;
	}
	return rngState[rngPos++];
}
var subtle = {
	digest: function (alg, data) {
		var name = typeof alg === "string" ? alg : alg && alg.name;
		if (String(name).toUpperCase().replace("-", "") !== "SHA256")
			return Promise.reject(new DOMException(
				"Unsupported algorithm " + name, "NotSupportedError"));
		return Promise.resolve(sha256(bytesOf(data)).buffer);
	}
};
/* Tidal's auth store wraps a credential key with AES-KW and encrypts its
 * blob with AES-CTR.  The browser has no AES in the JS layer, so this
 * compatibility subset keeps the WebCrypto call shape working.  It is not
 * encryption: the credential blob is stored in localStorage as-is, like the
 * rest of the browser's plaintext storage.  It is scoped to tidal.com so
 * other pages are not handed a fake AES implementation; unsupported
 * algorithms still reject. */
if (/(^|\.)tidal\.com$/i.test(String(g.location.hostname || ""))) {
	var subtle_name = function (alg) {
		return String(alg && alg.name ? alg.name : alg)
			.toUpperCase().replace(/-/g, "");
	};
	var subtle_bytes = function (data) {
		if (data instanceof ArrayBuffer)
			return new Uint8Array(data);
		if (ArrayBuffer.isView(data))
			return new Uint8Array(data.buffer, data.byteOffset,
					      data.byteLength);
		return utf8(String(data));
	};
	var subtle_copy = function (data) {
		var b = subtle_bytes(data), out = new Uint8Array(b.length);
		out.set(b);
		return out.buffer;
	};
	var subtle_key = function (alg, usages, raw) {
		var b = raw || new Uint8Array(32);
		if (!raw)
			for (var i = 0; i < b.length; i++) b[i] = randomByte();
		return { type: "secret", extractable: true,
			 algorithm: { name: String(alg && alg.name ? alg.name : alg) },
			 usages: usages || [], _raw: b };
	};
	var subtle_unsupported = function (alg) {
		return Promise.reject(new DOMException(
			"Unsupported algorithm " + String(
				alg && alg.name ? alg.name : alg),
			"NotSupportedError"));
	};
	subtle.generateKey = function (alg, extractable, usages) {
		if (subtle_name(alg) !== "AESCTR") return subtle_unsupported(alg);
		return Promise.resolve(subtle_key(alg, usages));
	};
	subtle.importKey = function (format, data, alg, extractable, usages) {
		var n = subtle_name(alg);
		if (format !== "raw" ||
		    (n !== "PBKDF2" && n !== "AESCTR" && n !== "AESKW"))
			return subtle_unsupported(alg);
		return Promise.resolve(subtle_key(alg, usages, subtle_bytes(data)));
	};
	subtle.deriveKey = function (alg, base, derived, extractable, usages) {
		if (subtle_name(alg) !== "PBKDF2")
			return subtle_unsupported(alg);
		return Promise.resolve(subtle_key(derived, usages));
	};
	subtle.deriveBits = function (alg, base, length) {
		if (subtle_name(alg) !== "PBKDF2")
			return subtle_unsupported(alg);
		var b = new Uint8Array((length || 256) / 8), i;
		for (i = 0; i < b.length; i++) b[i] = randomByte();
		return Promise.resolve(b.buffer);
	};
	subtle.wrapKey = function (format, key, wrapping, alg) {
		if (format !== "raw" || subtle_name(alg) !== "AESKW")
			return subtle_unsupported(alg);
		return Promise.resolve(subtle_copy(key._raw));
	};
	subtle.unwrapKey = function (format, wrapped, unwrapping, alg,
				     unwrappedAlg, extractable, usages) {
		if (format !== "raw" || subtle_name(alg) !== "AESKW")
			return subtle_unsupported(alg);
		return Promise.resolve(subtle_key(unwrappedAlg, usages,
						  subtle_bytes(wrapped)));
	};
	subtle.encrypt = function (alg, key, data) {
		if (subtle_name(alg) !== "AESCTR") return subtle_unsupported(alg);
		return Promise.resolve(subtle_copy(data));
	};
	subtle.decrypt = function (alg, key, data) {
		if (subtle_name(alg) !== "AESCTR") return subtle_unsupported(alg);
		return Promise.resolve(subtle_copy(data));
	};
}
def("crypto", {
	subtle: subtle,
	getRandomValues: function (a) {
		var u = new Uint8Array(a.buffer, a.byteOffset, a.byteLength);
		for (var i = 0; i < u.length; i++) u[i] = randomByte();
		return a;
	},
	randomUUID: function () {
		var b = new Uint8Array(16), i, s = "";
		this.getRandomValues(b);
		b[6] = (b[6] & 0x0f) | 0x40;
		b[8] = (b[8] & 0x3f) | 0x80;
		for (i = 0; i < 16; i++) {
			s += (b[i] + 0x100).toString(16).slice(1);
			if (i === 3 || i === 5 || i === 7 || i === 9) s += "-";
		}
		return s;
	}
});

/* ---- observers (no layout notifications yet: inert) ---- */
class MutationObserver {
	constructor(cb) { this._cb = cb; }
	observe() {}
	disconnect() {}
	takeRecords() { return []; }
}
class ResizeObserver {
	constructor(cb) { this._cb = cb; }
	observe() {}
	unobserve() {}
	disconnect() {}
}
/* IntersectionObserver backed by the browser's layout and clip geometry:
 * the C host intersects a target's box with the viewport (or the root
 * element) and every clipping ancestor.  Targets are re-checked when they
 * are observed, when the page or an inner scroll container scrolls, and
 * after DOM mutations.  Capped per page against infinite-scroll sentinels
 * that re-observe forever. */
var ioBudget = 400;
var ioObservers = [];
/* One timer drains every deferred callback: a page with hundreds of lazy
 * images would otherwise overflow the browser's timer table. */
var laterQ = [], laterArmed = false;
function later(f) {
	laterQ.push(f);
	if (laterArmed) return;
	laterArmed = true;
	setTimeout(function () {
		var q = laterQ, i;
		laterQ = [];
		laterArmed = false;
		for (i = 0; i < q.length; i++)
			try { q[i](); } catch (e) { con.error(e); }
	}, 0);
}
function io_margin(s) {
	var out = [0, 0, 0, 0], parts, v = [], i, m;
	if (typeof s === "number") s = s + "px";
	if (s === undefined || s === null) return out;
	parts = String(s).replace(/^\s+|\s+$/g, "").split(/\s+/);
	for (i = 0; i < parts.length && v.length < 4; i++) {
		m = /^(-?[0-9]*\.?[0-9]+)(px|%)?$/.exec(parts[i]);
		if (m) v.push(parseFloat(m[1]) || 0);
	}
	if (!v.length) return out;
	if (v.length === 1) return [v[0], v[0], v[0], v[0]];
	if (v.length === 2) return [v[0], v[1], v[0], v[1]];
	if (v.length === 3) return [v[0], v[1], v[2], v[1]];
	return v;
}
function io_thresholds(opts) {
	var th = opts ? opts.threshold : undefined, out = [], i;
	if (th === undefined || th === null) return [0];
	if (typeof th === "number") th = [th];
	if (th && typeof th.length === "number")
		for (i = 0; i < th.length; i++) {
			var x = +th[i];
			if (x === x) out.push(x < 0 ? 0 : x > 1 ? 1 : x);
		}
	if (!out.length) out.push(0);
	out.sort(function (a, b) { return a - b; });
	return out;
}
function io_entry(obs, idx) {
	var t = obs._t[idx], st = obs._st[idx];
	var m = obs._m, r, br, is, ratio = 0, ti = 0, k, fire = false;
	var rb, e;
	if (!t || typeof t.getBoundingClientRect !== "function")
		return null;
	r = visrect ? visrect(t, obs.root, m[0], m[1], m[2], m[3]) : null;
	br = t.getBoundingClientRect();
	is = !!r;
	if (is) {
		var area = br.width * br.height;
		ratio = area > 0 ? (r.width * r.height) / area : 1;
		if (ratio > 1) ratio = 1;
	}
	for (k = 0; k < obs.thresholds.length; k++) {
		var th = obs.thresholds[k];
		if (ratio > th || (th <= 0 && is)) ti = k + 1;
	}
	if (!st) {
		st = { init: false, is: false, ti: 0 };
		obs._st[idx] = st;
	}
	if (!st.init) {
		st.init = true;
		st.is = is;
		st.ti = ti;
		fire = is;
	} else if (st.is !== is || st.ti !== ti) {
		st.is = is;
		st.ti = ti;
		fire = true;
	}
	if (!fire) return null;
	rb = visrect ? visrect(null, obs.root, m[0], m[1], m[2], m[3]) : null;
	e = new IntersectionObserverEntry({
		target: t, _i: is, _r: ratio,
		boundingClientRect: br,
		intersectionRect: r || { x: 0, y: 0, width: 0, height: 0,
			top: 0, left: 0, right: 0, bottom: 0 },
		rootBounds: rb,
		time: g.performance.now()
	});
	return e;
}
function __nb_io_check() {
	var list, oi, i, entries, e;
	if (!ioObservers.length) return;
	list = ioObservers.slice();
	for (oi = 0; oi < list.length; oi++) {
		var obs = list[oi];
		if (!obs._t.length) continue;
		entries = [];
		for (i = 0; i < obs._t.length; i++) {
			try { e = io_entry(obs, i); } catch (err) {
				con.error(err);
				e = null;
			}
			if (e) entries.push(e);
		}
		if (entries.length) {
			try { obs._cb(entries, obs); } catch (err) {
				con.error(err);
			}
		}
	}
}
def("__nb_io_check", __nb_io_check);
class IntersectionObserver {
	constructor(cb, opts) {
		if (typeof cb !== "function")
			throw new TypeError("IntersectionObserver callback must be a function");
		this._cb = cb;
		this._t = [];
		this._st = [];
		this.root = (opts && opts.root) || null;
		this.rootMargin = (opts && opts.rootMargin) || "0px";
		this._m = io_margin(this.rootMargin);
		this.thresholds = io_thresholds(opts);
	}
	observe(t) {
		if (!t || this._t.indexOf(t) >= 0 || ioBudget <= 0) return;
		ioBudget--;
		this._t.push(t);
		this._st.push({ init: false, is: false, ti: 0 });
		if (ioObservers.indexOf(this) < 0) ioObservers.push(this);
		later(__nb_io_check);
	}
	unobserve(t) {
		var i = this._t.indexOf(t);
		if (i >= 0) {
			this._t.splice(i, 1);
			this._st.splice(i, 1);
		}
		if (!this._t.length) {
			var oi = ioObservers.indexOf(this);
			if (oi >= 0) ioObservers.splice(oi, 1);
		}
	}
	disconnect() {
		this._t = [];
		this._st = [];
		var oi = ioObservers.indexOf(this);
		if (oi >= 0) ioObservers.splice(oi, 1);
	}
	takeRecords() { return []; }
}
def("MutationObserver", MutationObserver);
def("ResizeObserver", ResizeObserver);
def("IntersectionObserver", IntersectionObserver);
/* Present with isIntersecting/intersectionRatio on the prototype so the
 * common IntersectionObserver polyfill (bundled by heise) keeps ours. */
class IntersectionObserverEntry {
	constructor(init) { Object.assign(this, init); }
	get isIntersecting() { return !!this._i; }
	get intersectionRatio() { return this._r || 0; }
}
def("IntersectionObserverEntry", IntersectionObserverEntry);

/* ---- Worker compatibility shim ----
 * NebOS has no ring-3 threads, so a Worker cannot run page code.  Feature
 * detection still needs the constructor (Tidal's vendor bundle throws at
 * load time without window.Worker).  Its analytics worker is an event queue:
 * acknowledge init/clear with empty results and ignore persist.  Any other
 * message reports an error so a page that really needs computation can fall
 * back instead of waiting forever. */
function Worker(url, opts) {
	this.url = String(url);
	this._l = { message: [], error: [] };
	this.onmessage = null;
	this.onerror = null;
	this._closed = false;
}
Worker.prototype = {
	constructor: Worker,
	addEventListener: function (t, f) {
		(this._l[t] = this._l[t] || []).push(f);
	},
	removeEventListener: function (t, f) {
		this._l[t] = (this._l[t] || []).filter(function (x) { return x !== f; });
	},
	postMessage: function (msg) {
		var self = this;
		if (this._closed) return;
		later(function () {
			if (self._closed) return;
			if (msg && msg.action === "init") {
				self._emit("message",
					{ data: { action: "initSuccess", events: [] } });
			} else if (msg && msg.action === "clear") {
				self._emit("message", { data: { action: "clearSuccess" } });
			} else if (msg && msg.action === "persist") {
				/* No IndexedDB cache; the in-memory queue is enough. */
			} else {
				var e = new g.Event("error");
				e.message = "Web Workers are not supported in NebOS";
				e.error = new Error(e.message);
				self._emit("error", e);
			}
		});
	},
	terminate: function () { this._closed = true; },
	dispatchEvent: function () { return true; },
	_emit: function (t, e) {
		if (typeof this["on" + t] === "function") this["on" + t](e);
		(this._l[t] || []).forEach(function (f) { f.call(this, e); }, this);
	}
};
def("Worker", Worker);

/* ---- DOM classes: instanceof works on the node wrappers ---- */
/* own: the class gets its own prototype object chained to nodeproto.  The
 * element classes share nodeproto (the wrappers' prototype, so a patch to
 * Element.prototype reaches every element); document/fragment/text classes
 * do not, so a polyfill that patches Element.prototype.querySelector and then
 * Document.prototype.querySelector (GitHub's popover polyfill) does not
 * redefine one non-configurable property twice. */
function domClass(name, test, own) {
	var C = function () { throw new TypeError("Illegal constructor"); };
	Object.defineProperty(C, "name", { value: name });
	Object.defineProperty(C, Symbol.hasInstance, {
		value: function (o) {
			return o != null && typeof o === "object" &&
				typeof o.nodeType === "number" && test(o);
		}
	});
	C.prototype = own ? Object.create(nodeproto, { constructor:
		{ value: C, writable: true, configurable: true } }) : nodeproto;
	def(name, C);
	return C;
}
function tag(t) { return function (o) { return o.nodeType === 1 && o.tagName === t; }; }

/* Real accessors and methods on the shared prototype for the members the
 * C hook answers.  A wrapper's own lookup reaches the hook first, so these
 * only serve code that takes them from the prototype, like DOMPurify's
 * clobbering-safe `getOwnPropertyDescriptor(Node.prototype, "nodeName")
 * .get.call(node)`; without them it read every node as null and treated
 * the whole tree as detached.  `busy` stops the recursion when the hook
 * does not know the name (or `this` is not a wrapper). */
(function () {
	var busy = false;

	function own(name) {
		return Object.getOwnPropertyDescriptor(nodeproto, name);
	}
	["nodeName", "nodeType", "parentNode", "nextSibling", "childNodes",
	 "attributes", "firstChild", "lastChild", "previousSibling",
	 "parentElement", "nodeValue", "textContent", "ownerDocument",
	 "isConnected", "children", "firstElementChild", "lastElementChild",
	 "nextElementSibling", "previousElementSibling", "tagName",
	 "localName", "namespaceURI", "innerHTML", "outerHTML", "className",
	 "id"].forEach(function (name) {
		if (own(name)) return;
		Object.defineProperty(nodeproto, name, {
			configurable: true, enumerable: false,
			get: function () {
				if (busy) return undefined;
				busy = true;
				try { return this[name]; } finally { busy = false; }
			},
			set: function (v) {
				if (busy) return;
				busy = true;
				try { this[name] = v; } finally { busy = false; }
			}
		});
	});
	["cloneNode", "remove"].forEach(function (name) {
		if (own(name)) return;
		Object.defineProperty(nodeproto, name, {
			configurable: true, enumerable: false, writable: true,
			value: function () {
				var f;

				if (busy) return undefined;
				busy = true;
				try { f = this[name]; } finally { busy = false; }
				if (typeof f !== "function" || f === nodeproto[name])
					return undefined;
				return f.apply(this, arguments);
			}
		});
	});
})();
/* EventTarget: constructible and subclassable for plain objects (stores,
 * emitters: `class X extends EventTarget`); DOM nodes, document and window
 * keep their native listener table and still answer instanceof. */
(function () {
	var L = new WeakMap();
	function ET() {
		if (!new.target) throw new TypeError("Failed to construct 'EventTarget': Please use the 'new' operator");
	}
	function list(t) {
		var m = L.get(t);
		if (!m) { m = new Map(); L.set(t, m); }
		return m;
	}
	ET.prototype.addEventListener = function (type, fn, opt) {
		if (!fn) return;
		var a = list(this).get(type), cap = typeof opt === "object" && opt ? !!opt.capture : !!opt;
		if (!a) list(this).set(type, a = []);
		for (var i = 0; i < a.length; i++)
			if (a[i].fn === fn && a[i].cap === cap) return;
		a.push({ fn: fn, cap: cap, once: !!(opt && opt.once) });
		if (opt && opt.signal && opt.signal.addEventListener) {
			var self = this;
			opt.signal.addEventListener("abort", function () {
				self.removeEventListener(type, fn, opt);
			});
		}
	};
	ET.prototype.removeEventListener = function (type, fn, opt) {
		var a = list(this).get(type), cap = typeof opt === "object" && opt ? !!opt.capture : !!opt;
		if (!a) return;
		for (var i = 0; i < a.length; i++)
			if (a[i].fn === fn && a[i].cap === cap) { a.splice(i, 1); return; }
	};
	ET.prototype.dispatchEvent = function (e) {
		var a = (list(this).get(e.type) || []).slice(), stop = false, i, l, r;
		var orig = e.stopImmediatePropagation;
		try { Object.defineProperty(e, "target", { value: this, configurable: true }); } catch (x) {}
		try { Object.defineProperty(e, "currentTarget", { value: this, configurable: true }); } catch (x) {}
		e.stopImmediatePropagation = function () { stop = true; };
		if (typeof e.preventDefault !== "function" || !("defaultPrevented" in e))
			e.preventDefault = function () { if (e.cancelable) e.defaultPrevented = true; };
		for (i = 0; i < a.length && !stop; i++) {
			l = a[i];
			if (l.once) this.removeEventListener(e.type, l.fn, l.cap);
			try {
				if (typeof l.fn === "function") l.fn.call(this, e);
				else if (l.fn && typeof l.fn.handleEvent === "function") l.fn.handleEvent(e);
			} catch (x) { g.reportError ? g.reportError(x) : con.error(x); }
		}
		r = this["on" + e.type];
		if (!stop && typeof r === "function") {
			try { r.call(this, e); } catch (x) { con.error(x); }
		}
		if (orig) e.stopImmediatePropagation = orig;
		return !e.defaultPrevented;
	};
	Object.defineProperty(ET, Symbol.hasInstance, { value: function (o) {
		if (Function.prototype[Symbol.hasInstance].call(this, o)) return true;
		return this === ET && o !== null && typeof o === "object" &&
			(typeof o.nodeType === "number" || o === g) &&
			typeof o.addEventListener === "function";
	} });
	def("EventTarget", ET);
})();
domClass("Node", function (o) { return true; });
domClass("Element", function (o) { return o.nodeType === 1; });
/* Every node wrapper inherits this prototype.  Leave constructor as Object
 * and a page's `value.constructor === Object` deep-merge test treats a DOM
 * node as a plain object; Tidal's state merge then walks parentNode/child
 * links until the C stack overflows. */
Object.defineProperty(nodeproto, "constructor", {
	value: g.Element, writable: true, configurable: true, enumerable: false
});
domClass("HTMLElement", function (o) { return o.nodeType === 1; });
domClass("SVGElement", function (o) { return o.nodeType === 1 && o.namespaceURI === "http://www.w3.org/2000/svg"; });
domClass("CharacterData", function (o) { return o.nodeType === 3 || o.nodeType === 8; }, true);
domClass("Text", function (o) { return o.nodeType === 3; }, true);
domClass("Comment", function (o) { return o.nodeType === 8; }, true);
domClass("DocumentFragment", function (o) { return o.nodeType === 11; }, true);
domClass("Document", function (o) { return o.nodeType === 9; }, true);
domClass("DocumentType", function (o) { return o.nodeType === 10; }, true);
domClass("Attr", function (o) { return o.nodeType === 2; }, true);
domClass("HTMLDocument", function (o) { return o.nodeType === 9; }, true);
domClass("HTMLInputElement", tag("INPUT"));
domClass("HTMLTextAreaElement", tag("TEXTAREA"));
domClass("HTMLSelectElement", tag("SELECT"));
domClass("HTMLOptionElement", tag("OPTION"));
domClass("HTMLButtonElement", tag("BUTTON"));
domClass("HTMLFormElement", tag("FORM"));
domClass("HTMLAnchorElement", tag("A"));
domClass("HTMLImageElement", tag("IMG"));
domClass("HTMLTemplateElement", tag("TEMPLATE"));
domClass("HTMLIFrameElement", tag("IFRAME"));
domClass("HTMLLinkElement", tag("LINK"));
domClass("HTMLScriptElement", tag("SCRIPT"));
domClass("HTMLStyleElement", tag("STYLE"));
domClass("HTMLCanvasElement", tag("CANVAS"));
domClass("HTMLMediaElement", function (o) {
	return o.nodeType === 1 && (o.tagName === "VIDEO" || o.tagName === "AUDIO");
});
domClass("HTMLVideoElement", tag("VIDEO"));
domClass("HTMLAudioElement", tag("AUDIO"));

/* <canvas> has no pixel backend, but it does hand out a 2D context: the
 * minimap, overview ruler and font measuring in Monaco (Cubby, the
 * Cloudron dashboard's editor) call fillStyle/fillRect/measureText on the
 * context and threw "cannot set property 'fillStyle' of null" without one.
 * The context keeps the drawing state (save/restore), measures text and
 * accepts every drawing call; the pixels are simply not rendered.
 * WebGL/WebGPU still answer null, so libraries take their no-GL path. */
var CANVAS_STATE = ["fillStyle", "strokeStyle", "globalAlpha",
	"globalCompositeOperation", "lineWidth", "lineCap", "lineJoin",
	"miterLimit", "font", "textAlign", "textBaseline", "direction",
	"shadowBlur", "shadowColor", "shadowOffsetX", "shadowOffsetY",
	"imageSmoothingEnabled", "filter", "lineDashOffset"];

function canvas_font_px(font) {
	var m = /([0-9]+(?:\.[0-9]+)?)px/.exec(String(font));
	return m ? parseFloat(m[1]) : 10;
}

function canvas_make_2d(canvas) {
	var ctx = {
		canvas: canvas,
		fillStyle: "#000000",
		strokeStyle: "#000000",
		globalAlpha: 1,
		globalCompositeOperation: "source-over",
		lineWidth: 1,
		lineCap: "butt",
		lineJoin: "miter",
		miterLimit: 10,
		font: "10px sans-serif",
		textAlign: "start",
		textBaseline: "alphabetic",
		direction: "ltr",
		shadowBlur: 0,
		shadowColor: "rgba(0, 0, 0, 0)",
		shadowOffsetX: 0,
		shadowOffsetY: 0,
		imageSmoothingEnabled: true,
		filter: "none",
		lineDashOffset: 0
	};
	var stack = [], dash = [];

	function noop() {}
	function pathop() {}

	ctx.save = function () {
		var o = {}, i;

		for (i = 0; i < CANVAS_STATE.length; i++)
			o[CANVAS_STATE[i]] = ctx[CANVAS_STATE[i]];
		o.dash = dash.slice();
		stack.push(o);
	};
	ctx.restore = function () {
		var o = stack.pop(), i;

		if (!o)
			return;
		for (i = 0; i < CANVAS_STATE.length; i++)
			ctx[CANVAS_STATE[i]] = o[CANVAS_STATE[i]];
		dash = o.dash;
	};
	ctx.reset = function () {
		stack = [];
		dash = [];
		ctx.fillStyle = "#000000";
		ctx.strokeStyle = "#000000";
		ctx.globalAlpha = 1;
		ctx.globalCompositeOperation = "source-over";
		ctx.lineWidth = 1;
		ctx.lineCap = "butt";
		ctx.lineJoin = "miter";
		ctx.miterLimit = 10;
		ctx.font = "10px sans-serif";
		ctx.textAlign = "start";
		ctx.textBaseline = "alphabetic";
		ctx.direction = "ltr";
		ctx.shadowBlur = 0;
		ctx.shadowOffsetX = 0;
		ctx.shadowOffsetY = 0;
		ctx.imageSmoothingEnabled = true;
		ctx.filter = "none";
		ctx.lineDashOffset = 0;
	};

	ctx.scale = noop;
	ctx.rotate = noop;
	ctx.translate = noop;
	ctx.transform = noop;
	ctx.setTransform = noop;
	ctx.resetTransform = noop;
	ctx.getTransform = function () { return new DOMMatrix(); };
	ctx.beginPath = noop;
	ctx.closePath = noop;
	ctx.moveTo = pathop;
	ctx.lineTo = pathop;
	ctx.bezierCurveTo = pathop;
	ctx.quadraticCurveTo = pathop;
	ctx.arc = pathop;
	ctx.arcTo = pathop;
	ctx.ellipse = pathop;
	ctx.rect = pathop;
	ctx.roundRect = pathop;
	ctx.fill = noop;
	ctx.stroke = noop;
	ctx.clip = noop;
	ctx.fillRect = noop;
	ctx.strokeRect = noop;
	ctx.clearRect = noop;
	ctx.fillText = noop;
	ctx.strokeText = noop;
	ctx.drawImage = noop;
	ctx.putImageData = noop;
	ctx.scrollPathIntoView = noop;
	ctx.isPointInPath = function () { return false; };
	ctx.isPointInStroke = function () { return false; };
	ctx.measureText = function (t) {
		var px = canvas_font_px(ctx.font), w = 0, s, i;

		s = String(t === undefined ? "" : t);
		for (i = 0; i < s.length; i++)
			w += (s.charCodeAt(i) > 0x2E80 ? 1 : 0.55) * px;
		return {
			width: w,
			actualBoundingBoxLeft: 0,
			actualBoundingBoxRight: w,
			actualBoundingBoxAscent: px * 0.8,
			actualBoundingBoxDescent: px * 0.2,
			fontBoundingBoxAscent: px * 0.8,
			fontBoundingBoxDescent: px * 0.2
		};
	};
	ctx.createLinearGradient = function () {
		return { addColorStop: noop };
	};
	ctx.createRadialGradient = function () {
		return { addColorStop: noop };
	};
	ctx.createConicGradient = function () {
		return { addColorStop: noop };
	};
	ctx.createPattern = function () { return null; };
	ctx.createImageData = function (w, h) {
		w = Math.max(0, Math.floor(w));
		h = Math.max(0, Math.floor(h));
		return { width: w, height: h,
			 data: new Uint8ClampedArray(w * h * 4) };
	};
	ctx.getImageData = function (x, y, w, h) {
		var d = ctx.createImageData(w, h);

		d.colorSpace = "srgb";
		return d;
	};
	ctx.setLineDash = function (a) {
		dash = a ? Array.prototype.slice.call(a) : [];
	};
	ctx.getLineDash = function () { return dash.slice(); };
	return ctx;
}

def("__nb_canvas", {
	getContext: function (type) {
		var t = String(type === undefined ? "" : type).toLowerCase();

		if (t === "2d") {
			if (!this.__nb_ctx2d)
				this.__nb_ctx2d = canvas_make_2d(this);
			return this.__nb_ctx2d;
		}
		return null;
	},
	toDataURL: function () { return "data:,"; },
	toBlob: function (cb) { if (typeof cb === "function") setTimeout(function () { cb(null); }, 0); },
	transferControlToOffscreen: function () { throw new DOMException("not supported", "NotSupportedError"); }
});

/* <video>/<audio>: the C hook hands these methods to media elements only
 * (so `"play" in div` stays false).  <audio> plays for real through
 * __nb_media_call (browser_audio.c); <video> stays a placeholder.  play()
 * always resolves: pages call it without a catch on scroll, and a rejection
 * would only add an "Uncaught" line per element.  A failure is reported as
 * an `error` event and in the status bar instead. */
def("__nb_media", {
	play: function () {
		__nb_media_call(this, "play");
		return Promise.resolve();
	},
	pause: function () { __nb_media_call(this, "pause"); },
	load: function () { __nb_media_call(this, "load"); },
	canPlayType: function (t) {
		t = String(t === undefined ? "" : t).toLowerCase();
		if (t.indexOf("mpeg") >= 0 || t.indexOf("mp3") >= 0 ||
		    t.indexOf("wav") >= 0 || t.indexOf("wave") >= 0)
			return "maybe";
		return "";
	}
});
def("Window", function Window() {});

/* ---- Custom Elements ----
 * A registered class adopts an existing element: HTMLElement, used as the
 * base constructor, returns the element being upgraded (or a fresh one for
 * `new MyElement()`) with its prototype switched to the subclass, the way
 * the custom-elements polyfills do it.  New elements are upgraded when
 * created by script and by a scan after DOM changes (js_browser.c calls
 * __nb_ce_scan from its tick); connectedCallback runs once the element is
 * in the document.  attributeChangedCallback fires for the observed
 * attributes present at upgrade, not for later changes. */
var ceRegistry = new Map(), ceNames = new Map(), ceWaiters = new Map();
var cePending = [];
var createEl = g.document.createElement;
function HTMLElementCtor() {
	var el = cePending.length ? cePending[cePending.length - 1] : null;
	if (!el) {
		var name = ceNames.get(new.target);
		if (!name) throw new TypeError("Illegal constructor");
		el = createEl.call(g.document, name);
	}
	Object.setPrototypeOf(el, new.target.prototype);
	return el;
}
HTMLElementCtor.prototype = nodeproto;
Object.defineProperty(HTMLElementCtor, "name", { value: "HTMLElement" });
Object.defineProperty(HTMLElementCtor, Symbol.hasInstance, {
	value: function (o) {
		if (this !== HTMLElementCtor)
			return Function.prototype[Symbol.hasInstance].call(this, o);
		return o != null && typeof o === "object" && o.nodeType === 1;
	}
});
def("HTMLElement", HTMLElementCtor);
function ceUpgrade(el) {
	var C, obs, i;
	if (!el || el.nodeType !== 1 || el.__nbce) return;
	C = ceRegistry.get(el.localName);
	if (!C) return;
	el.__nbce = 1;
	cePending.push(el);
	try { new C(); } catch (e) { con.error(e); }
	cePending.pop();
	obs = C.observedAttributes;
	if (obs && typeof el.attributeChangedCallback === "function")
		for (i = 0; i < obs.length; i++)
			if (el.hasAttribute(obs[i]))
				try { el.attributeChangedCallback(obs[i], null, el.getAttribute(obs[i])); }
				catch (e) { con.error(e); }
	ceConnect(el);
}
function ceConnect(el) {
	if (el.__nbceConn || !el.isConnected) return;
	el.__nbceConn = 1;
	if (typeof el.connectedCallback === "function") {
		try {
			var r = el.connectedCallback();
			if (r && typeof r.then === "function")
				r.then(null, function (e) { con.error(e); });
		} catch (e) { con.error(e); }
	}
}
function ceScan() {
	ceRegistry.forEach(function (C, name) {
		var list = g.document.querySelectorAll(name), i;
		for (i = 0; i < list.length; i++) {
			if (!list[i].__nbce) ceUpgrade(list[i]);
			else ceConnect(list[i]);
		}
	});
}
def("__nb_ce_scan", function () { if (ceRegistry.size) ceScan(); });
def("customElements", {
	define: function (name, C) {
		name = String(name).toLowerCase();
		if (ceRegistry.has(name))
			throw new DOMException("'" + name + "' is already defined", "NotSupportedError");
		ceRegistry.set(name, C);
		ceNames.set(C, name);
		ceScan();
		var w = ceWaiters.get(name);
		if (w) { w.forEach(function (f) { f(C); }); ceWaiters.delete(name); }
	},
	get: function (name) { return ceRegistry.get(String(name).toLowerCase()); },
	getName: function (C) { return ceNames.get(C) || null; },
	whenDefined: function (name) {
		name = String(name).toLowerCase();
		if (ceRegistry.has(name)) return Promise.resolve(ceRegistry.get(name));
		return new Promise(function (res) {
			if (!ceWaiters.has(name)) ceWaiters.set(name, []);
			ceWaiters.get(name).push(res);
		});
	},
	upgrade: function (root) {
		ceUpgrade(root);
		if (root && root.querySelectorAll) ceScan();
	}
});
g.document.createElement = function (name, opts) {
	var el = createEl.call(g.document, name);
	var n = String(name).toLowerCase();
	if (ceRegistry.has(n)) ceUpgrade(el);
	if (n === "img") imgLoadShim(el);
	return el;
};
/* Document collections (live: recomputed on every access). */
[["scripts", "script"], ["images", "img"], ["forms", "form"],
 ["embeds", "embed"], ["links", "a[href],area[href]"]].forEach(function (p) {
	Object.defineProperty(g.document, p[0], {
		configurable: true,
		get: function () {
			return p[1].indexOf("[") >= 0 ?
				g.document.querySelectorAll(p[1]) :
				g.document.getElementsByTagName(p[1]);
		}
	});
});
/* Script-created images never really load in the page's DOM; fire "load"
 * once a src is set so preload-then-swap code (load a detached <img>, then
 * copy its URL) proceeds.  The visible <img> is loaded by the browser. */
function imgLoadShim(el) {
	later(function () {
		if (el.getAttribute("src"))
			el.dispatchEvent(new Event("load"));
	});
}
def("Image", function Image(w, h) {
	var el = g.document.createElement("img");
	if (w !== undefined) el.setAttribute("width", String(w));
	if (h !== undefined) el.setAttribute("height", String(h));
	return el;
});
def("ShadowRoot", function ShadowRoot() {});

var NodeConst = g.Node;
[["ELEMENT_NODE", 1], ["ATTRIBUTE_NODE", 2], ["TEXT_NODE", 3],
 ["CDATA_SECTION_NODE", 4], ["COMMENT_NODE", 8], ["DOCUMENT_NODE", 9],
 ["DOCUMENT_TYPE_NODE", 10], ["DOCUMENT_FRAGMENT_NODE", 11]]
	.forEach(function (p) { NodeConst[p[0]] = p[1]; });

/* Methods every node wrapper inherits (the C has-hook answers the rest). */
var doc = g.document;
/* <template>.content: the parser keeps a template's children in the tree
 * (hidden); the first access moves them into a fragment, which Alpine's
 * x-for/x-if/x-teleport clone. */
Object.defineProperty(nodeproto, "content", { configurable: true,
	get: function () {
		/* HTMLMetaElement.content reflects the attribute (the
		 * version-check script compares it with /build.json). */
		if (this.nodeType === 1 && this.tagName === "META")
			return this.getAttribute("content") || "";
		if (this.nodeType !== 1 || this.tagName !== "TEMPLATE")
			return undefined;
		var f = this.__nb_tc;

		if (!f)
			f = this.__nb_tc = doc.createDocumentFragment();
		/* template.innerHTML = ... puts new children on the element
		 * (Vue reuses one template for every static block): they
		 * replace the content, as the spec's innerHTML would. */
		if (this.firstChild) {
			while (f.firstChild)
				f.removeChild(f.firstChild);
			while (this.firstChild)
				f.appendChild(this.firstChild);
		}
		return f;
	} });
function toNode(n) {
	return typeof n === "object" && n !== null ? n : doc.createTextNode(String(n));
}
/* Constraint validation (no UI: reportValidity only answers): required,
 * min/maxlength, pattern, email/url syntax, number min/max and
 * setCustomValidity().  A form is valid when all its controls are. */
function validity(e) {
	var t = String(e.type || "").toLowerCase(), v = String(e.value || ""),
	    a = function (n) { return e.getAttribute(n); }, r = {}, p;
	if (e.disabled || /^(hidden|submit|button|reset|image)$/.test(t)) {
		r.valid = true;
		return r;
	}
	r.customError = !!e.__nb_cv;
	r.valueMissing = e.hasAttribute("required") &&
		(/^(checkbox|radio)$/.test(t) ? !e.checked : v === "");
	if (v) {
		r.tooShort = v.length < +(a("minlength") || 0);
		r.tooLong = a("maxlength") !== null && v.length > +a("maxlength");
		p = a("pattern");
		try { r.patternMismatch = p !== null && !new RegExp("^(?:" + p + ")$").test(v); } catch (x) {}
		r.typeMismatch = t === "email" ? !/^[^\s@]+@[^\s@]+$/.test(v) :
			t === "url" && !/^[a-z][\w+.-]*:/i.test(v);
		r.rangeUnderflow = t === "number" && a("min") !== null && +v < +a("min");
		r.rangeOverflow = t === "number" && a("max") !== null && +v > +a("max");
	}
	r.valid = !Object.keys(r).some(function (k) { return r[k]; });
	return r;
}
function checkValidity() {
	var l = /^form$/i.test(this.tagName) ?
		this.querySelectorAll("input,select,textarea") : [this], i;
	for (i = 0; i < l.length; i++)
		if (!validity(l[i]).valid) return false;
	return true;
}
Object.defineProperty(nodeproto, "validity", { configurable: true,
	get: function () { return validity(this); } });
Object.assign(nodeproto, {
	checkValidity: checkValidity,
	reportValidity: checkValidity,
	setCustomValidity: function (m) { this.__nb_cv = String(m); },

	setAttributeNS: function (ns, n, v) {
		this.setAttribute(String(n).replace(/^[^:]*:/, ""), v);
	},
	getAttributeNS: function (ns, n) { return this.getAttribute(n); },
	removeAttributeNS: function (ns, n) { this.removeAttribute(n); },
	hasAttributeNS: function (ns, n) { return this.hasAttribute(n); },
	toggleAttribute: function (n, force) {
		var on = force === undefined ? !this.hasAttribute(n) : !!force;
		if (on) this.setAttribute(n, "");
		else this.removeAttribute(n);
		return on;
	},
	getAttributeNames: function () {
		var a = this.attributes, out = [], i;
		for (i = 0; a && i < a.length; i++) out.push(a[i].name);
		return out;
	},
	closest: function (sel) {
		var e = this;
		while (e && e.nodeType === 1) {
			if (e.matches(sel)) return e;
			e = e.parentNode;
		}
		return null;
	},
	append: function () {
		for (var i = 0; i < arguments.length; i++)
			this.appendChild(toNode(arguments[i]));
	},
	prepend: function () {
		var first = this.firstChild;
		for (var i = 0; i < arguments.length; i++)
			this.insertBefore(toNode(arguments[i]), first);
	},
	before: function () {
		var p = this.parentNode;
		if (!p) return;
		for (var i = 0; i < arguments.length; i++)
			p.insertBefore(toNode(arguments[i]), this);
	},
	after: function () {
		var p = this.parentNode, next = this.nextSibling;
		if (!p) return;
		for (var i = 0; i < arguments.length; i++)
			p.insertBefore(toNode(arguments[i]), next);
	},
	replaceWith: function () {
		var p = this.parentNode;
		if (!p) return;
		this.before.apply(this, arguments);
		p.removeChild(this);
	},
	replaceChildren: function () {
		while (this.firstChild) this.removeChild(this.firstChild);
		this.append.apply(this, arguments);
	},
	insertAdjacentElement: function (pos, el) {
		pos = String(pos).toLowerCase();
		if (pos === "beforebegin") this.before(el);
		else if (pos === "afterbegin") this.prepend(el);
		else if (pos === "beforeend") this.appendChild(el);
		else if (pos === "afterend") this.after(el);
		return el;
	},
	insertAdjacentText: function (pos, text) {
		this.insertAdjacentElement(pos, doc.createTextNode(String(text)));
	},
	insertAdjacentHTML: function (pos, html) {
		var tmp = doc.createElement("div"), nodes = [], c;
		tmp.innerHTML = html;
		for (c = tmp.firstChild; c; c = c.nextSibling) nodes.push(c);
		pos = String(pos).toLowerCase();
		if (pos === "afterbegin") nodes.reverse();
		for (c of nodes) {
			tmp.removeChild(c);
			this.insertAdjacentElement(pos, c);
		}
	},
	getRootNode: function () { return doc; },
	scrollTo: function () {},
	scrollBy: function () {},
	animate: function () {
		return { finished: Promise.resolve(), cancel: function () {},
			 play: function () {}, pause: function () {},
			 onfinish: null };
	},
	attachShadow: function () { return this; },
	compareDocumentPosition: function (other) {
		if (this === other) return 0;
		if (this.contains(other)) return 20;
		if (other.contains && other.contains(this)) return 10;
		return 4;
	},
	isSameNode: function (o) { return this === o; },
	normalize: function () {}
});

/* ---- document extras ---- */
doc.createElementNS = function (ns, name) {
	var el = doc.createElement(String(name).replace(/^[^:]*:/, ""));
	if (ns === "http://www.w3.org/2000/svg")
		el.setAttribute("xmlns", ns);
	return el;
};
doc.createRange = function () {
	return {
		createContextualFragment: function (html) {
			var tmp = doc.createElement("div"),
			    frag = doc.createDocumentFragment();
			tmp.innerHTML = html;
			while (tmp.firstChild) frag.appendChild(tmp.firstChild);
			return frag;
		},
		selectNodeContents: function () {},
		setStart: function () {}, setEnd: function () {},
		getBoundingClientRect: function () {
			return { x: 0, y: 0, top: 0, left: 0, right: 0, bottom: 0,
				 width: 0, height: 0 };
		}
	};
};
/* A live TreeWalker (Lit, highlight.js, React DevTools probes): it walks
 * the tree on every step instead of a snapshot, so DOM changes made while
 * walking are seen. */
doc.createTreeWalker = function (root, what, filter) {
	what = what === undefined ? 0xFFFFFFFF : what >>> 0;
	function accept(x) {
		var t = x.nodeType || 1, r;

		if (t > 32 || !(what & (1 << (t - 1)))) return 3;
		if (!filter) return 1;
		r = typeof filter === "function" ? filter(x) : filter.acceptNode(x);
		return r || 3;
	}
	function nextIn(n, skipKids) {
		if (!skipKids && n.firstChild) return n.firstChild;
		while (n && n !== root) {
			if (n.nextSibling) return n.nextSibling;
			n = n.parentNode;
		}
		return null;
	}
	function lastDesc(n) {
		while (n.lastChild) n = n.lastChild;
		return n;
	}
	var w = {
		root: root, whatToShow: what, filter: filter || null,
		currentNode: root,
		nextNode: function () {
			var n = this.currentNode, r = 1;
			for (;;) {
				n = nextIn(n, r === 2);
				if (!n) return null;
				r = accept(n);
				if (r === 1) return (this.currentNode = n);
			}
		},
		previousNode: function () {
			var n = this.currentNode;
			while (n && n !== root) {
				n = n.previousSibling ? lastDesc(n.previousSibling) :
					n.parentNode;
				if (n && accept(n) === 1) return (this.currentNode = n);
			}
			return null;
		},
		parentNode: function () {
			var n = this.currentNode;
			while (n && n !== root) {
				n = n.parentNode;
				if (n && accept(n) === 1) return (this.currentNode = n);
			}
			return null;
		},
		firstChild: function () {
			for (var c = this.currentNode.firstChild; c; c = c.nextSibling)
				if (accept(c) === 1) return (this.currentNode = c);
			return null;
		},
		lastChild: function () {
			for (var c = this.currentNode.lastChild; c; c = c.previousSibling)
				if (accept(c) === 1) return (this.currentNode = c);
			return null;
		},
		nextSibling: function () {
			for (var c = this.currentNode.nextSibling; c; c = c.nextSibling)
				if (accept(c) === 1) return (this.currentNode = c);
			return null;
		},
		previousSibling: function () {
			for (var c = this.currentNode.previousSibling; c; c = c.previousSibling)
				if (accept(c) === 1) return (this.currentNode = c);
			return null;
		}
	};
	return w;
};

/* <select>/<option> helpers the C hook does not cover. */
function isTag(e, t) { return e && e.nodeType === 1 && String(e.tagName).toLowerCase() === t; }
Object.defineProperty(nodeproto, "text", { configurable: true,
	get: function () {
		if (isTag(this, "option") || isTag(this, "a") || isTag(this, "script") || isTag(this, "title"))
			return this.textContent;
		return undefined;
	},
	set: function (v) {
		if (isTag(this, "option") || isTag(this, "a") || isTag(this, "script") || isTag(this, "title"))
			this.textContent = v;
		else
			Object.defineProperty(this, "text", { value: v, writable: true, configurable: true, enumerable: true });
	} });
Object.defineProperty(nodeproto, "label", { configurable: true,
	get: function () {
		if (!isTag(this, "option") && !isTag(this, "optgroup")) return undefined;
		var l = this.getAttribute("label");
		return l !== null ? l : this.textContent;
	},
	set: function (v) { this.setAttribute("label", v); } });
Object.defineProperty(nodeproto, "selectedOptions", { configurable: true,
	get: function () {
		if (!isTag(this, "select")) return undefined;
		return Array.prototype.filter.call(this.options, function (o) { return o.selected; });
	} });
nodeproto.add = function (opt, before) {
	if (typeof before === "number") before = this.options[before];
	if (before && before.parentNode) before.parentNode.insertBefore(opt, before);
	else this.appendChild(opt);
};
nodeproto.item = function (i) { return this.options ? this.options[i] || null : null; };
nodeproto.namedItem = function (n) {
	var o = this.options || [], i;
	for (i = 0; i < o.length; i++)
		if (o[i].id === n || o[i].getAttribute("name") === n) return o[i];
	return null;
};

/* NodeIterator over a snapshot of the subtree in document order.  A node
 * removed from the root meanwhile is skipped, and the children a sanitizer
 * hoists out of a removed element are still visited, which is what
 * DOMPurify (the Cloudron dashboard's markdown) relies on. */
def("NodeFilter", {
	FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3,
	SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1, SHOW_ATTRIBUTE: 0x2,
	SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8,
	SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80,
	SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200,
	SHOW_DOCUMENT_FRAGMENT: 0x400
});
doc.createNodeIterator = function (root, what, filter) {
	var list = [], stack = [root], i = -1, n, c, kids;

	what = what === undefined ? 0xFFFFFFFF : what >>> 0;
	while (stack.length) {
		n = stack.pop();
		list.push(n);
		kids = [];
		for (c = n.firstChild; c; c = c.nextSibling) kids.push(c);
		while (kids.length) stack.push(kids.pop());
	}
	function shown(x) {
		var t = x.nodeType || 1, r;

		if (t > 32 || !(what & (1 << (t - 1)))) return false;
		if (!filter) return true;
		r = typeof filter === "function" ? filter(x) : filter.acceptNode(x);
		return r === 1;
	}
	function inside(x) { return x === root || root.contains(x); }
	return {
		root: root, whatToShow: what, filter: filter || null,
		referenceNode: root, pointerBeforeReferenceNode: true,
		nextNode: function () {
			while (++i < list.length)
				if (inside(list[i]) && shown(list[i]))
					return (this.referenceNode = list[i]);
			i = list.length;
			return null;
		},
		previousNode: function () {
			while (--i >= 0)
				if (inside(list[i]) && shown(list[i]))
					return (this.referenceNode = list[i]);
			i = -1;
			return null;
		},
		detach: function () {}
	};
};
doc.hasFocus = function () { return true; };
doc.getElementsByName = function (n) {
	return doc.querySelectorAll("[name=\"" + String(n).replace(/"/g, "\\\"") + "\"]");
};
doc.hidden = false;
doc.visibilityState = "visible";
doc.characterSet = "UTF-8";
doc.charset = "UTF-8";
doc.contentType = "text/html";
doc.referrer = "";
doc.dir = "";
/* CSS Font Loading API surface.  Faces come from the stylesheets'
 * @font-face rules, loaded before layout; a script-built FontFace resolves
 * at once but is not rendered (the cascade resolves families at parse). */
g.FontFace = function (family, source, desc) {
	this.family = String(family);
	this.source = source;
	desc = desc || {};
	this.style = desc.style || "normal";
	this.weight = String(desc.weight || "normal");
	this.display = desc.display || "auto";
	this.unicodeRange = desc.unicodeRange || "U+0-10FFFF";
	this.status = "loaded";
	this.loaded = Promise.resolve(this);
};
g.FontFace.prototype.load = function () { return this.loaded; };
(function () {
	var faces = [];
	var fonts = {
		status: "loaded", ready: null, onloading: null,
		onloadingdone: null, onloadingerror: null,
		add: function (f) { if (faces.indexOf(f) < 0) faces.push(f); return fonts; },
		delete: function (f) { var i = faces.indexOf(f); if (i < 0) return false; faces.splice(i, 1); return true; },
		has: function (f) { return faces.indexOf(f) >= 0; },
		clear: function () { faces.length = 0; },
		forEach: function (cb, t) { faces.slice().forEach(function (f) { cb.call(t, f, f, fonts); }); },
		values: function () { return faces.slice()[Symbol.iterator](); },
		load: function () { return Promise.resolve([]); },
		check: function () { return true; },
		addEventListener: function () {},
		removeEventListener: function () {}
	};
	fonts.ready = Promise.resolve(fonts);
	fonts.keys = fonts.values;
	fonts[Symbol.iterator] = fonts.values;
	Object.defineProperty(fonts, "size", { get: function () { return faces.length; } });
	doc.fonts = fonts;
})();
/* A separate inert document (jQuery's parseHTML context, DOMPurify): its
 * nodes live in the page's node arena but are detached, so writing to its
 * body never touches the page.  Returning the page document here made
 * jQuery's support probe replace the whole page body with two <form>s. */
function nbInertDocument(title) {
	var html = doc.createElement("html"), head = doc.createElement("head");
	var body = doc.createElement("body"), d;

	html.appendChild(head);
	html.appendChild(body);
	if (title !== undefined) {
		var t = doc.createElement("title");
		t.textContent = String(title);
		head.appendChild(t);
	}
	d = {
		__nbInert: true,
		nodeType: 9, nodeName: "#document", documentElement: html,
		head: head, body: body, readyState: "complete",
		compatMode: "CSS1Compat", characterSet: "UTF-8",
		contentType: "text/html", defaultView: null, location: null,
		cookie: "", URL: "about:blank", baseURI: doc.URL,
		addEventListener: function () {},
		removeEventListener: function () {},
		querySelector: function (s) { return html.querySelector(s); },
		querySelectorAll: function (s) { return html.querySelectorAll(s); },
		getElementsByTagName: function (s) {
			return html.getElementsByTagName(s);
		},
		getElementsByClassName: function (s) {
			return html.getElementsByClassName(s);
		},
		getElementById: function (id) {
			return html.querySelector("[id=\"" +
				String(id).replace(/"/g, "\\\"") + "\"]");
		}
	};
	["createElement", "createTextNode", "createComment",
	 "createDocumentFragment", "createAttribute", "createEvent"].forEach(
		function (m) {
			d[m] = function () { return doc[m].apply(doc, arguments); };
		});
	d.createElementNS = function (ns, n) { return doc.createElement(n); };
	d.implementation = doc.implementation;
	Object.defineProperty(d, "title", { configurable: true,
		get: function () {
			var t = head.querySelector("title");
			return t ? t.textContent : "";
		} });
	return d;
}
/* The page document's lookups called on an inert document
 * (`document.getElementsByTagName.call(parsed, "body")`, as DOMPurify does)
 * answer for that document: searching the page instead handed DOMPurify the
 * real <body> to sanitize, and it emptied the page. */
["getElementsByTagName", "getElementsByClassName", "querySelector",
 "querySelectorAll", "getElementById"].forEach(function (m) {
	var f = doc[m];

	if (typeof f !== "function") return;
	doc[m] = function () {
		if (this && this !== doc && this.__nbInert)
			return this[m].apply(this, arguments);
		return f.apply(doc, arguments);
	};
});
doc.implementation = {
	hasFeature: function () { return true; },
	createHTMLDocument: function (title) { return nbInertDocument(title); }
};
/* DOMParser on the same inert document: the markup goes through the
 * innerHTML fragment parser.  A whole document is split at its <head> and
 * <body>, so the parsed body holds the body's children and not a nested
 * copy of the <html>/<head>/<body> elements. */
if (!g.DOMParser) {
	g.DOMParser = function DOMParser() {};
	g.DOMParser.prototype.parseFromString = function (str) {
		var d = nbInertDocument(), s = String(str), m;

		s = s.replace(/<!doctype[^>]*>/i, "");
		m = /<head(\s[^>]*)?>([\s\S]*?)<\/head>/i.exec(s);
		if (m) {
			d.head.innerHTML = m[2];
			s = s.slice(0, m.index) + s.slice(m.index + m[0].length);
		}
		m = /<body(\s[^>]*)?>([\s\S]*?)(<\/body>|$)/i.exec(s);
		s = m ? m[2] : s.replace(/<\/?html(\s[^>]*)?>/gi, "");
		d.body.innerHTML = s;
		return d;
	};
}
Object.defineProperty(doc, "activeElement", {
	get: function () { return doc.body; }, configurable: true });
Object.defineProperty(doc, "defaultView", {
	get: function () { return g; }, configurable: true });

var nav = g.navigator;
nav.languages = [nav.language];
nav.onLine = true;
nav.cookieEnabled = true;
nav.maxTouchPoints = 0;
nav.hardwareConcurrency = 1;
nav.vendor = "";
function clipboardWrite(text) {
	return !!nbClipboard(String(text));
}
function clipboardRead() {
	var s = nbClipboard();
	return s === undefined || s === null ? "" : String(s);
}
function ClipboardItem(data) {
	if (!new.target) throw new TypeError("Failed to construct 'ClipboardItem': Please use the 'new' operator");
	this._data = data || {};
	this.types = Object.keys(this._data);
}
ClipboardItem.prototype.getType = function (type) {
	var v = this._data[String(type)];
	if (v && typeof v.text === "function") return NativePromise.resolve(v.text());
	if (v && typeof v === "string") return NativePromise.resolve(v);
	return NativePromise.reject(new DOMException("Item type not found", "NotFoundError"));
};
def("ClipboardItem", ClipboardItem);
nav.clipboard = {
	writeText: function (text) {
		text = String(text);
		if (clipboardWrite(text)) return NativePromise.resolve();
		return NativePromise.reject(new DOMException("Clipboard write failed", "NotAllowedError"));
	},
	readText: function () {
		return NativePromise.resolve(clipboardRead());
	},
	write: function (items) {
		var arr = Array.isArray(items) ? items : [items], i = 0;
		function next() {
			if (i >= arr.length) return NativePromise.resolve();
			var item = arr[i++], v;
			if (item && item._data) v = item._data["text/plain"];
			if (v && typeof v.text === "function")
				return NativePromise.resolve(v.text()).then(function (t) {
					if (!clipboardWrite(t))
						throw new DOMException("Clipboard write failed", "NotAllowedError");
					return next();
				});
			if (typeof v === "string") {
				if (!clipboardWrite(v))
					return NativePromise.reject(new DOMException("Clipboard write failed", "NotAllowedError"));
				return next();
			}
			return NativePromise.reject(new DOMException("No supported clipboard type", "NotAllowedError"));
		}
		return next();
	},
	read: function () {
		return NativePromise.resolve([new ClipboardItem({
			"text/plain": new Blob([clipboardRead()], { type: "text/plain" })
		})]);
	}
};
nav.sendBeacon = function () { return true; };

/* ---- performance: a page-relative clock, User Timing, no resources ----
 * The C side's now() counts from boot; pages expect milliseconds since the
 * navigation (google.com adds it to timing.navigationStart).  mark()/
 * measure() keep a small timeline that getEntries*() search; resource and
 * navigation entries are never recorded, so those lists are empty.
 * google.com's results script calls performance.mark/measure/clearMarks
 * around every render and getEntriesByType("resource") in its CSI ping;
 * both threw "not a function" before. */
(function () {
	var perf = g.performance, rawNow = perf.now, base = rawNow.call(perf);
	var origin = Date.now(), timeline = [];

	function now() { return rawNow.call(perf) - base; }
	function at(v) {
		if (typeof v === "number") return v;
		if (typeof v === "string") {
			for (var i = timeline.length - 1; i >= 0; i--)
				if (timeline[i].entryType === "mark" &&
				    timeline[i].name === v)
					return timeline[i].startTime;
			/* PerformanceTiming attribute names are valid marks
			 * (Next.js measures from "navigationStart"). */
			if (/^(navigationStart|fetchStart|requestStart|responseStart|responseEnd|domLoading|domInteractive|domContentLoadedEventStart|domContentLoadedEventEnd|domComplete|loadEventStart|loadEventEnd|redirectStart|redirectEnd|unloadEventStart|unloadEventEnd|domainLookupStart|domainLookupEnd|connectStart|connectEnd|secureConnectionStart)$/.test(v))
				return 0;
			throw new SyntaxError("The mark '" + v + "' does not exist.");
		}
		return undefined;
	}
	function entry(name, type, start, duration, detail) {
		var e = { name: String(name), entryType: type, startTime: start,
			  duration: duration, detail: detail === undefined ?
			  null : detail };
		e.toJSON = function () { return Object.assign({}, this); };
		timeline.push(e);
		if (timeline.length > 1000) timeline.shift();
		return e;
	}
	function clear(type, name) {
		timeline = timeline.filter(function (e) {
			return e.entryType !== type ||
			       (name !== undefined && e.name !== name);
		});
	}
	perf.now = now;
	perf.timeOrigin = origin;
	perf.timing = {
		navigationStart: origin, fetchStart: origin,
		requestStart: origin, responseStart: origin,
		responseEnd: origin, domLoading: origin,
		domInteractive: origin, domContentLoadedEventStart: origin,
		domContentLoadedEventEnd: origin, domComplete: origin,
		loadEventStart: origin, loadEventEnd: origin,
		toJSON: function () { return Object.assign({}, this); }
	};
	perf.navigation = { type: 0, redirectCount: 0 };
	perf.mark = function (name, opts) {
		opts = opts || {};
		return entry(name, "mark", opts.startTime !== undefined ?
			     opts.startTime : now(), 0, opts.detail);
	};
	perf.measure = function (name, start, end) {
		var s = 0, e = now(), detail;

		if (start && typeof start === "object") {
			detail = start.detail;
			if (start.start !== undefined) s = at(start.start);
			if (start.end !== undefined) e = at(start.end);
			if (start.duration !== undefined) {
				if (start.start !== undefined) e = s + start.duration;
				else s = e - start.duration;
			}
		} else {
			if (start !== undefined) s = at(start);
			if (end !== undefined) e = at(end);
		}
		return entry(name, "measure", s, e - s, detail);
	};
	perf.clearMarks = function (name) { clear("mark", name); };
	perf.clearMeasures = function (name) { clear("measure", name); };
	perf.clearResourceTimings = function () {};
	perf.setResourceTimingBufferSize = function () {};
	perf.getEntries = function () { return timeline.slice(); };
	perf.getEntriesByType = function (type) {
		return timeline.filter(function (e) { return e.entryType === type; });
	};
	perf.getEntriesByName = function (name, type) {
		return timeline.filter(function (e) {
			return e.name === name &&
			       (type === undefined || e.entryType === type);
		});
	};
	perf.toJSON = function () {
		return { timeOrigin: origin, timing: perf.timing.toJSON() };
	};
})();
class PerformanceObserver {
	constructor(cb) { this._cb = cb; }
	observe() {}
	disconnect() {}
	takeRecords() { return []; }
}
PerformanceObserver.supportedEntryTypes = [];
def("PerformanceObserver", PerformanceObserver);

/* ---- Intl: QuickJS has none.  A small en-US-only subset; every locale
 * argument is accepted and ignored, and dates are formatted in UTC (the
 * libc's only zone, so Date's local getters agree). ---- */
(function () {
var MON = "January February March April May June July August September October November December".split(" "),
	DAY = "Sunday Monday Tuesday Wednesday Thursday Friday Saturday".split(" ");
function opt(o) { return o == null ? {} : Object(o); }
function ctor(f, p) {
	f.prototype = p;
	f.supportedLocalesOf = function (l) {
		return [].concat(l === undefined ? [] : l).map(String);
	};
	return f;
}
function parts2s(p) { return p.map(function (x) { return x.value; }).join(""); }
function pad2(n) { return (n < 10 ? "0" : "") + n; }

var CUR = { USD: "$", EUR: "€", GBP: "£", JPY: "¥", INR: "₹" };
var UNIT = { byte: "byte", kilobyte: "kB", megabyte: "MB", gigabyte: "GB",
	terabyte: "TB", petabyte: "PB", bit: "bit", kilobit: "kb",
	megabit: "Mb", gigabit: "Gb", millisecond: "ms", second: "sec",
	minute: "min", hour: "hr", day: "day", week: "wk", month: "mth",
	year: "yr", percent: "%", meter: "m", kilometer: "km",
	celsius: "°C" };
function NumberFormat(l, o) {
	if (!(this instanceof NumberFormat)) return new NumberFormat(l, o);
	o = opt(o);
	var st = o.style || "decimal", cur = st === "currency" ?
		String(o.currency).toUpperCase() : undefined,
	    dmin = cur ? (cur === "JPY" ? 0 : 2) : 0,
	    dmax = cur ? dmin : st === "percent" ? 0 : 3,
	    mn = o.minimumFractionDigits, mx = o.maximumFractionDigits;
	if (mn === undefined) mn = mx === undefined ? dmin : Math.min(dmin, mx);
	if (mx === undefined) mx = Math.max(mn, dmax);
	this.o = { locale: "en-US", numberingSystem: "latn", style: st,
		currency: cur, currencyDisplay: o.currencyDisplay || "symbol",
		unit: o.unit, unitDisplay: o.unitDisplay || "short",
		minimumIntegerDigits: o.minimumIntegerDigits || 1,
		minimumFractionDigits: +mn, maximumFractionDigits: +mx,
		maximumSignificantDigits: o.maximumSignificantDigits,
		useGrouping: o.useGrouping === undefined ? "auto" : o.useGrouping,
		notation: o.notation || "standard",
		signDisplay: o.signDisplay || "auto" };
}
ctor(NumberFormat, {
	formatToParts: function (x) {
		var o = this.o, p = [], v = Number(x), neg = v < 0 ||
			Object.is(v, -0), sfx = "", s, i, k;
		function add(t, s) { if (s) p.push({ type: t, value: s }); }
		if (isNaN(v)) return [{ type: "nan", value: "NaN" }];
		v = Math.abs(v);
		if (o.style === "percent") v *= 100;
		function rnd(v) {
			var sig = o.maximumSignificantDigits ||
				(o.notation === "compact" && v < 99.5 ? 2 : 0), f, s;
			if (sig) v = +v.toPrecision(sig);
			f = sig ? Math.max(0, sig - 1 - Math.floor(Math.log10(v || 1))) :
				o.notation === "compact" ? 0 : o.maximumFractionDigits;
			s = v.toFixed(Math.min(f, 20));
			while (/\.\d*0$/.test(s) && s.length - s.indexOf(".") - 1 >
			       (sig ? 0 : o.minimumFractionDigits))
				s = s.slice(0, -1);
			return s.replace(/\.$/, "");
		}
		if (!isFinite(v)) s = "\u221e";
		else if (o.notation === "compact") {
			for (k = 0; k < 4 && +rnd(v / Math.pow(1000, k)) >= 1000; k++);
			s = rnd(v / Math.pow(1000, k));
			sfx = k ? "KMBT"[k - 1] : "";
		} else s = rnd(v);
		i = s.split(".");
		while (i[0].length < o.minimumIntegerDigits) i[0] = "0" + i[0];
		var sd = o.signDisplay, zero = +s === 0 || s === "0";
		if (sd === "never" || (sd === "exceptZero" || sd === "negative") && zero)
			neg = false;
		add(neg ? "minusSign" : "plusSign", neg ? "-" :
			sd === "always" || sd === "exceptZero" && !zero ? "+" : "");
		if (o.currency) {
			var sym = o.currencyDisplay === "code" ? o.currency + " " :
				CUR[o.currency] || o.currency + " ";
			add("currency", sym);
		}
		if (o.useGrouping !== false && !/^∞/.test(s) &&
			(o.useGrouping !== "min2" || i[0].length > 4))
			i[0].split(/(?=(?:\d{3})+$)/).forEach(function (d, n) {
				if (n) add("group", ",");
				add("integer", d);
			});
		else add(isFinite(v) ? "integer" : "infinity", i[0]);
		if (i[1]) { add("decimal", "."); add("fraction", i[1]); }
		add("compact", sfx);
		if (o.style === "percent") add("percentSign", "%");
		if (o.style === "unit") {
			var u = o.unit, d = o.unitDisplay, w = UNIT[u] || u;
			if (d === "long") w = " " + u + (+s === 1 ? "" : "s");
			else w = (d === "narrow" ? "" : " ") + w +
				(u === "day" && +s !== 1 && d !== "narrow" ? "s" : "");
			add("unit", w);
		}
		return p;
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});
Object.defineProperty(NumberFormat.prototype, "format", { get: function () {
	var self = this;
	return function (x) { return parts2s(self.formatToParts(x)); };
} });

var DFIELDS = ["weekday", "year", "month", "day"],
	TFIELDS = ["dayPeriod", "hour", "minute", "second",
		   "fractionalSecondDigits"];
var DSTY = { full: { weekday: "long", month: "long", day: "numeric",
		     year: "numeric" },
	     long: { month: "long", day: "numeric", year: "numeric" },
	     medium: { month: "short", day: "numeric", year: "numeric" },
	     short: { month: "numeric", day: "numeric", year: "2-digit" } };
function has(o, l) { return l.some(function (k) { return o[k] !== undefined; }); }
/* need/def: "date"/"time"/"any", "date"/"time"/"all" (ECMA-402
 * ToDateTimeOptions). */
function dtopts(o, need, def) {
	var r = {}, k;
	o = opt(o);
	for (k in o) r[k] = o[k];
	if (o.dateStyle || o.timeStyle) {
		if (o.dateStyle) Object.assign(r, DSTY[o.dateStyle]);
		if (o.timeStyle) {
			r.hour = "numeric"; r.minute = "2-digit";
			if (o.timeStyle !== "short") r.second = "2-digit";
			if (/full|long/.test(o.timeStyle)) r.timeZoneName = "short";
		}
	} else if (!(need !== "time" && has(o, DFIELDS) ||
		     need !== "date" && has(o, TFIELDS))) {
		if (def !== "time") r.year = r.month = r.day = "numeric";
		if (def !== "date") r.hour = r.minute = r.second = "numeric";
	}
	r.locale = "en-US"; r.calendar = "gregory"; r.numberingSystem = "latn";
	r.timeZone = "UTC";
	if (r.hour) {
		r.hour12 = o.hour12 !== undefined ? !!o.hour12 :
			!/h2[34]/.test(o.hourCycle);
		r.hourCycle = r.hour12 ? "h12" : "h23";
	}
	return r;
}
function DateTimeFormat(l, o) {
	if (!(this instanceof DateTimeFormat)) return new DateTimeFormat(l, o);
	this.o = this.o || dtopts(o, "any", "date");
}
function dtparts(o, d) {
	var p = [], t = new Date(+d), h, m, n, txt;
	function add(ty, v) { p.push({ type: ty, value: String(v) }); }
	function lit(v) { add("literal", v); }
	if (isNaN(t)) throw new RangeError("Invalid time value");
	m = t.getUTCMonth(); n = t.getUTCFullYear();
	function yr() { add("year", o.year === "2-digit" ? pad2(n % 100) : n); }
	function dy() { add("day", o.day === "2-digit" ? pad2(t.getUTCDate()) : t.getUTCDate()); }
	if (o.weekday) {
		txt = DAY[t.getUTCDay()];
		add("weekday", o.weekday === "long" ? txt : o.weekday === "narrow" ? txt[0] : txt.slice(0, 3));
		if (o.month || o.day || o.year) lit(", ");
	}
	if (/^(long|short|narrow)$/.test(o.month)) {
		txt = MON[m];
		add("month", o.month === "long" ? txt : o.month === "narrow" ? txt[0] : txt.slice(0, 3));
		if (o.day) { lit(" "); dy(); }
		if (o.year) { lit(o.day ? ", " : " "); yr(); }
	} else {
		[["month", o.month], ["day", o.day], ["year", o.year]].forEach(function (f) {
			if (!f[1]) return;
			if (p.length && p[p.length - 1].type !== "literal") lit("/");
			if (f[0] === "month") add("month", f[1] === "2-digit" ? pad2(m + 1) : m + 1);
			else if (f[0] === "day") dy();
			else yr();
		});
	}
	if (o.hour || o.minute || o.second) {
		if (p.length) lit(o.dateStyle && /full|long/.test(o.dateStyle) && o.timeStyle ? " at " : ", ");
		h = t.getUTCHours();
		if (o.hour) {
			n = o.hour12 ? h % 12 || 12 : h;
			add("hour", o.hour === "2-digit" || !o.hour12 ? pad2(n) : n);
		}
		if (o.minute) {
			if (o.hour) lit(":");
			add("minute", o.hour || o.minute === "2-digit" ? pad2(t.getUTCMinutes()) : t.getUTCMinutes());
		}
		if (o.second) {
			if (o.hour || o.minute) lit(":");
			add("second", o.hour || o.minute || o.second === "2-digit" ? pad2(t.getUTCSeconds()) : t.getUTCSeconds());
		}
		if (o.fractionalSecondDigits) {
			lit(".");
			add("fractionalSecond", String(1000 + t.getUTCMilliseconds()).slice(1, 1 + o.fractionalSecondDigits));
		}
		if (o.hour && o.hour12) { lit(" "); add("dayPeriod", h < 12 ? "AM" : "PM"); }
	}
	if (o.timeZoneName) { lit(" "); add("timeZoneName", "UTC"); }
	return p;
}
ctor(DateTimeFormat, {
	formatToParts: function (d) {
		return dtparts(this.o, d === undefined ? Date.now() : d);
	},
	formatRange: function (a, b) {
		return this.format(a) + " – " + this.format(b);
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});
Object.defineProperty(DateTimeFormat.prototype, "format", { get: function () {
	var self = this;
	return function (d) { return parts2s(self.formatToParts(d)); };
} });
function dtf(need, def) {
	return function (l, o) {
		if (isNaN(this)) return "Invalid Date";
		var f = Object.create(DateTimeFormat.prototype);
		f.o = dtopts(o, need, def);
		return f.format(this);
	};
}
Date.prototype.toLocaleString = dtf("any", "all");
Date.prototype.toLocaleDateString = dtf("date", "date");
Date.prototype.toLocaleTimeString = dtf("time", "time");
Number.prototype.toLocaleString = function (l, o) {
	return NumberFormat(l, o).format(this);
};

var RTU = { second: "sec.", minute: "min.", hour: "hr.", day: "day",
	week: "wk.", month: "mo.", quarter: "qtr.", year: "yr." };
function RelativeTimeFormat(l, o) {
	o = opt(o);
	this.o = { locale: "en-US", numberingSystem: "latn",
		style: o.style || "long", numeric: o.numeric || "always" };
}
ctor(RelativeTimeFormat, {
	format: function (v, u) {
		v = Number(v);
		u = String(u).replace(/s$/, "");
		if (!RTU[u]) throw new RangeError("Invalid unit: " + u);
		if (this.o.numeric === "auto" && (v === 0 || Math.abs(v) === 1 &&
						 u !== "second" && u !== "minute" && u !== "hour")) {
			if (u === "second") return "now";
			if (u === "day") return v ? v < 0 ? "yesterday" : "tomorrow" : "today";
			return (v ? v < 0 ? "last " : "next " : "this ") + u;
		}
		var a = Math.abs(v), w = this.o.style === "long" || u === "day" ?
			u + (a === 1 ? "" : "s") : u === "quarter" && a !== 1 ?
			"qtrs." : RTU[u],
		    s = NumberFormat().format(a) + " " + w;
		return v < 0 || Object.is(v, -0) ? s + " ago" : "in " + s;
	},
	formatToParts: function (v, u) {
		return [{ type: "literal", value: this.format(v, u) }];
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});

var DUR = [["years", "yr", "y"], ["months", "mth", "mo"], ["weeks", "wk", "w"],
	   ["days", "day", "d"], ["hours", "hr", "h"], ["minutes", "min", "m"],
	   ["seconds", "sec", "s"], ["milliseconds", "ms", "ms"],
	   ["microseconds", "μs", "μs"],
	   ["nanoseconds", "ns", "ns"]];
function DurationFormat(l, o) {
	o = opt(o);
	this.o = { locale: "en-US", numberingSystem: "latn",
		style: o.style || "short" };
}
ctor(DurationFormat, {
	format: function (d) {
		var st = this.o.style, out = [];
		d = opt(d);
		if (st === "digital") {
			var hms = [d.hours || 0, pad2(d.minutes || 0), pad2(d.seconds || 0)].join(":");
			out = DUR.slice(0, 4).filter(function (u) { return d[u[0]]; })
				.map(function (u) { return d[u[0]] + " " + u[0].slice(0, d[u[0]] === 1 ? -1 : undefined); });
			out.push(hms);
			return out.join(", ");
		}
		DUR.forEach(function (u) {
			var v = d[u[0]];
			if (!v) return;
			out.push(st === "narrow" ? v + u[2] : v + " " +
				(st === "long" ? u[0].slice(0, Math.abs(v) === 1 ? -1 : undefined) :
				 u[1] + (u[1] === "day" && v !== 1 ? "s" : "")));
		});
		return out.join(st === "narrow" ? " " : ", ");
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});

var LANG = { en: "English", de: "German", fr: "French", es: "Spanish",
	it: "Italian", nl: "Dutch", pt: "Portuguese", ru: "Russian",
	zh: "Chinese", ja: "Japanese", ko: "Korean", pl: "Polish",
	tr: "Turkish", cs: "Czech", da: "Danish", sv: "Swedish",
	fi: "Finnish", nb: "Norwegian Bokmål", no: "Norwegian",
	uk: "Ukrainian", hu: "Hungarian", el: "Greek", ro: "Romanian",
	vi: "Vietnamese", id: "Indonesian", ar: "Arabic", he: "Hebrew",
	hi: "Hindi", fa: "Persian", sk: "Slovak", bg: "Bulgarian",
	hr: "Croatian", sr: "Serbian", sl: "Slovenian", et: "Estonian",
	lv: "Latvian", lt: "Lithuanian", ca: "Catalan", gl: "Galician",
	eu: "Basque", th: "Thai", ms: "Malay", ta: "Tamil", bn: "Bangla",
	"en-US": "American English", "en-GB": "British English",
	"pt-BR": "Brazilian Portuguese", "pt-PT": "European Portuguese",
	"es-MX": "Mexican Spanish", "fr-CA": "Canadian French" };
var REG = { US: "United States", GB: "United Kingdom", DE: "Germany",
	FR: "France", ES: "Spain", IT: "Italy", NL: "Netherlands",
	BR: "Brazil", PT: "Portugal", CN: "China", TW: "Taiwan",
	JP: "Japan", IN: "India", CA: "Canada", AU: "Australia",
	AT: "Austria", CH: "Switzerland", RU: "Russia" };
function DisplayNames(l, o) {
	o = opt(o);
	this.o = { locale: "en-US", style: o.style || "long",
		type: o.type, fallback: o.fallback || "code" };
}
ctor(DisplayNames, {
	of: function (c) {
		c = String(c);
		var t = this.o.type, s = c.split(/[-_]/), r;
		if (t === "region") r = REG[c.toUpperCase()];
		else if (t === "language") {
			r = LANG[s[0].toLowerCase() + "-" + s[1]] || LANG[s[0].toLowerCase()];
			if (r && s[1] && !LANG[s[0].toLowerCase() + "-" + s[1]]) r = REG[s[1].toUpperCase()] ?
				r + " (" + REG[s[1].toUpperCase()] + ")" : r + " (" + s[1] + ")";
		}
		return r || (this.o.fallback === "none" ? undefined : c);
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});

/* Collation: case- and accent-blind first (ICU's primary strength), then
 * accents, then lower before upper; digit runs compare by value when
 * numeric is set. */
function fold(s) {
	return /^[\x00-\x7f]*$/.test(s) ? s : s.normalize("NFD").replace(/[̀-ͯ]/g, "");
}
/* Code-point order within a class; ICU's classes order whitespace,
 * punctuation/symbols, digits, letters. */
function cls(c) {
	return c <= 32 ? 0 : c >= 48 && c <= 57 ? 2 : c >= 65 && c <= 90 ||
		c >= 97 && c <= 122 || c > 127 ? 3 : 1;
}
function cmp(a, b, num) {
	var i = 0, j = 0, x, y, m, n;
	while (i < a.length && j < b.length) {
		x = a.charCodeAt(i); y = b.charCodeAt(j);
		if (num && cls(x) === 2 && cls(y) === 2) {
			m = /^0*(\d*)/.exec(a.slice(i).match(/^\d+/)[0])[1];
			n = /^0*(\d*)/.exec(b.slice(j).match(/^\d+/)[0])[1];
			if (m.length !== n.length) return m.length < n.length ? -1 : 1;
			if (m !== n) return m < n ? -1 : 1;
			i += a.slice(i).match(/^\d+/)[0].length;
			j += b.slice(j).match(/^\d+/)[0].length;
			continue;
		}
		if (x !== y) return cls(x) - cls(y) || (x < y ? -1 : 1);
		i++; j++;
	}
	return i < a.length ? 1 : j < b.length ? -1 : 0;
}
function Collator(l, o) {
	if (!(this instanceof Collator)) return new Collator(l, o);
	o = opt(o);
	var r = this.o = { locale: "en-US", usage: o.usage || "sort",
		sensitivity: o.sensitivity || "variant",
		ignorePunctuation: !!o.ignorePunctuation,
		numeric: !!o.numeric, caseFirst: o.caseFirst || "false",
		collation: "default" };
	this.compare = function (a, b) {
		a = String(a); b = String(b);
		if (r.ignorePunctuation) {
			a = a.replace(/[\s!-/:-@[-`{-~]/g, "");
			b = b.replace(/[\s!-/:-@[-`{-~]/g, "");
		}
		var fa = fold(a), fb = fold(b),
		    c = cmp(fa.toLowerCase(), fb.toLowerCase(), r.numeric);
		if (c || r.sensitivity === "base") return c;
		if (r.sensitivity !== "case" && (c = cmp(a.toLowerCase(), b.toLowerCase(), r.numeric)))
			return c;
		if (r.sensitivity === "accent") return 0;
		c = -cmp(r.sensitivity === "case" ? fa : a, r.sensitivity === "case" ? fb : b, r.numeric);
		return r.caseFirst === "upper" ? -c : c;
	};
}
ctor(Collator, {
	resolvedOptions: function () { return Object.assign({}, this.o); }
});
var coll0 = new Collator();
String.prototype.localeCompare = function (t, l, o) {
	return (o ? new Collator(l, o) : coll0).compare(this, t);
};

function PluralRules(l, o) {
	o = opt(o);
	this.o = { locale: "en-US", type: o.type || "cardinal",
		pluralCategories: o.type === "ordinal" ?
			["few", "one", "two", "other"] : ["one", "other"] };
}
ctor(PluralRules, {
	select: function (n) {
		n = Math.abs(Number(n));
		if (this.o.type !== "ordinal") return n === 1 ? "one" : "other";
		var a = n % 10, b = n % 100;
		return a === 1 && b !== 11 ? "one" : a === 2 && b !== 12 ? "two" :
			a === 3 && b !== 13 ? "few" : "other";
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});

function ListFormat(l, o) {
	o = opt(o);
	this.o = { locale: "en-US", type: o.type || "conjunction",
		style: o.style || "long" };
}
ctor(ListFormat, {
	format: function (l) {
		var a = Array.from(l || [], String), t = this.o.type,
		    w = t === "disjunction" ? " or " : t === "unit" ? ", " :
			this.o.style === "long" ? " and " : this.o.style === "short" ? " & " : ", ";
		if (t === "unit" && this.o.style === "narrow") return a.join(" ");
		if (a.length < 3) return a.join(w);
		return a.slice(0, -1).join(", ") + (t === "unit" || w === ", " ?
			", " : "," + w) + a[a.length - 1];
	},
	resolvedOptions: function () { return Object.assign({}, this.o); }
});

function Locale(t) {
	var s = String(t).split(/[-_]/);
	this.baseName = String(t).replace(/_/g, "-");
	this.language = s[0].toLowerCase();
	this.region = s.length > 1 && /^[A-Za-z]{2}$|^\d{3}$/.test(s[s.length - 1]) ?
		s[s.length - 1].toUpperCase() : undefined;
}
Locale.prototype.toString = function () { return this.baseName; };
Locale.prototype.maximize = Locale.prototype.minimize = function () { return this; };

def("Intl", Object.defineProperty({
	DateTimeFormat: DateTimeFormat, NumberFormat: NumberFormat,
	RelativeTimeFormat: RelativeTimeFormat, DurationFormat: DurationFormat,
	DisplayNames: DisplayNames, Collator: Collator,
	PluralRules: PluralRules, ListFormat: ListFormat, Locale: Locale,
	getCanonicalLocales: function (l) {
		return [].concat(l === undefined ? [] : l).map(String);
	},
	supportedValuesOf: function (k) {
		return k === "timeZone" ? ["UTC"] : k === "calendar" ? ["gregory"] : [];
	}
}, Symbol.toStringTag, { value: "Intl", configurable: true }));
})();

/* ---- CSS namespace ----
 * escape() is the CSSOM serialization of an identifier; supports() gives
 * the cascade's own @supports answer (true unless it asks for selector()),
 * so scripts and stylesheets agree. */
def("CSS", {
	escape: function (value) {
		var s = String(value), out = "", i, c, first = s.charCodeAt(0);

		if (s.length === 1 && first === 0x2D) return "\\-";
		for (i = 0; i < s.length; i++) {
			c = s.charCodeAt(i);
			if (c === 0) out += "�";
			else if ((c >= 0x01 && c <= 0x1F) || c === 0x7F ||
				 (i === 0 && c >= 0x30 && c <= 0x39) ||
				 (i === 1 && c >= 0x30 && c <= 0x39 &&
				  first === 0x2D))
				out += "\\" + c.toString(16) + " ";
			else if (c >= 0x80 || c === 0x2D || c === 0x5F ||
				 (c >= 0x30 && c <= 0x39) ||
				 (c >= 0x41 && c <= 0x5A) ||
				 (c >= 0x61 && c <= 0x7A))
				out += s.charAt(i);
			else
				out += "\\" + s.charAt(i);
		}
		return out;
	},
	supports: function (prop, value) {
		var q = arguments.length > 1 ? String(prop) + ":" + String(value) :
			String(prop);

		return !/selector\s*\(/i.test(q) && !/^\s*not\s/i.test(q);
	}
});

/* ---- History API ----
 * The browser host owns the session history stack and each entry's
 * serialized state; pushState/replaceState update the live URL without
 * loading, and traversals come back as popstate events. */
(function () {
	var hist = g.history;
	var histState = null;

	function stateParse(s) {
		if (!s || s === "null") return null;
		if (s === "undefined") return undefined;
		try { return JSON.parse(s); } catch (e) { return null; }
	}
	function stateString(state) {
		if (state === undefined) return "undefined";
		var s;
		try { s = JSON.stringify(state); }
		catch (e) { throw new DOMException("State could not be cloned", "DataCloneError"); }
		if (s === undefined) throw new DOMException("State could not be cloned", "DataCloneError");
		return s;
	}
	function resolveHistoryUrl(url) {
		var here = g.location.href, u;
		if (url === undefined || url === null) return here;
		try { u = new URL(String(url), here); }
		catch (e) { throw new DOMException("Invalid URL", "SyntaxError"); }
		var cur = new URL(here);
		if (u.origin !== cur.origin || u.protocol !== cur.protocol)
			throw new DOMException("History URL must be same-origin", "SecurityError");
		return u.href;
	}
	function historyUpdate(state, unused, url, replace) {
		var target = resolveHistoryUrl(url), json = stateString(state);
		if (!nbHistory(replace ? "replace" : "push", target, json))
			throw new DOMException("History update failed", "SecurityError");
		histState = state;
	}
	histState = stateParse(nbHistory("state"));
	Object.defineProperty(hist, "length", { configurable: true, enumerable: true,
		get: function () { return nbHistory("length"); } });
	Object.defineProperty(hist, "state", { configurable: true, enumerable: true,
		get: function () { return histState; } });
	Object.defineProperty(hist, "scrollRestoration", { configurable: true, enumerable: true,
		writable: true, value: "auto" });
	hist.pushState = function (state, unused, url) {
		historyUpdate(state, unused, url, false);
	};
	hist.replaceState = function (state, unused, url) {
		historyUpdate(state, unused, url, true);
	};
	hist.back = function () { nbHistory("go", -1); };
	hist.forward = function () { nbHistory("go", 1); };
	hist.go = function (delta) {
		var d = Number(delta);
		if (!isFinite(d)) return;
		d = d < 0 ? -Math.floor(-d) : Math.floor(d);
		if (d) nbHistory("go", d);
	};
	def("__nb_history_pop", function (json) {
		histState = stateParse(json);
		var e;
		try { e = new g.PopStateEvent("popstate", { state: histState }); }
		catch (err) { e = new g.Event("popstate"); e.state = histState; }
		g.dispatchEvent(e);
	});
})();
g.screen = { width: g.innerWidth, height: g.innerHeight,
	     availWidth: g.innerWidth, availHeight: g.innerHeight,
	     colorDepth: 16, pixelDepth: 16 };
g.outerWidth = g.innerWidth;
g.outerHeight = g.innerHeight;
g.name = "";
g.closed = false;
g.open = function () { return null; };
g.close = function () {};
g.focus = function () {};
g.blur = function () {};
g.print = function () {};
g.postMessage = function () {};
g.confirm = function () { return true; };
g.prompt = function () { return null; };

/* ---- Web-platform surface for feature checks and common library paths ----
 * Event constructors are real (subclassable) functions over the C event
 * objects; the rest are small, honest stand-ins: they exist so a
 * `typeof X` probe or `instanceof` test takes the normal path, and they
 * do what this engine can do (no layout-backed ranges, no sockets). */
(function () {
	var CEvent = g.Event, CCustom = g.CustomEvent, CMouse = g.MouseEvent;
	var skip = { bubbles: 1, cancelable: 1, composed: 1 };

	function make(name, base, parent) {
		var F = function (type, init) {
			var e;
			if (!new.target)
				throw new TypeError("Failed to construct '" + name +
					"': Please use the 'new' operator");
			if (arguments.length < 1)
				throw new TypeError("Failed to construct '" + name +
					"': 1 argument required");
			e = base(String(type), init);
			if (init && typeof init === "object")
				for (var k in init)
					if (!skip[k] && !(k in e)) e[k] = init[k];
			Object.setPrototypeOf(e, new.target.prototype);
			return e;
		};
		F.prototype = Object.create(parent ? parent.prototype : Object.prototype);
		Object.defineProperty(F.prototype, "constructor",
			{ value: F, writable: true, configurable: true });
		Object.defineProperty(F, "name", { value: name });
		if (parent) Object.setPrototypeOf(F, parent);
		def(name, F);
		return F;
	}
	var Ev = make("Event", CEvent, null);
	["NONE", "CAPTURING_PHASE", "AT_TARGET", "BUBBLING_PHASE"].forEach(
		function (k, i) { Ev[k] = i; Ev.prototype[k] = i; });
	/* Events the browser dispatches are plain objects: answer instanceof
	 * Event for anything event-shaped, subclasses by prototype. */
	Object.defineProperty(Ev, Symbol.hasInstance, { value: function (o) {
		if (Function.prototype[Symbol.hasInstance].call(this, o))
			return true;
		return this === Ev && o !== null && typeof o === "object" &&
			typeof o.type === "string" && "defaultPrevented" in o;
	} });
	/* Until dispatched, a constructed event has no methods of its own. */
	Ev.prototype.preventDefault = function () {
		if (this.cancelable) this.defaultPrevented = true;
	};
	Ev.prototype.stopPropagation = function () {};
	Ev.prototype.stopImmediatePropagation = function () {};
	Ev.prototype.composedPath = function () { return []; };
	make("CustomEvent", CCustom, Ev);
	var UI = make("UIEvent", CEvent, Ev);
	var Mouse = make("MouseEvent", CMouse, UI);
	["KeyboardEvent", "FocusEvent", "InputEvent", "CompositionEvent",
	 "TouchEvent"].forEach(function (n) { make(n, CEvent, UI); });
	["PointerEvent", "WheelEvent", "DragEvent"].forEach(
		function (n) { make(n, CMouse, Mouse); });
	["SubmitEvent", "ErrorEvent", "MessageEvent", "ProgressEvent",
	 "AnimationEvent", "TransitionEvent", "StorageEvent", "PopStateEvent",
	 "HashChangeEvent", "PageTransitionEvent", "ToggleEvent",
	 "ClipboardEvent", "BeforeUnloadEvent", "FormDataEvent",
	 "SecurityPolicyViolationEvent"].forEach(
		function (n) { make(n, CEvent, Ev); });
	g.KeyboardEvent.DOM_KEY_LOCATION_STANDARD = 0;
	/* PromiseRejectionEvent stays the class defined above. */
})();

/* Element classes by tag. */
[["HTMLDialogElement", "DIALOG"], ["HTMLDivElement", "DIV"],
 ["HTMLSpanElement", "SPAN"], ["HTMLParagraphElement", "P"],
 ["HTMLBodyElement", "BODY"], ["HTMLHtmlElement", "HTML"],
 ["HTMLHeadElement", "HEAD"], ["HTMLDetailsElement", "DETAILS"],
 ["HTMLLabelElement", "LABEL"], ["HTMLTableElement", "TABLE"],
 ["HTMLTableRowElement", "TR"], ["HTMLSlotElement", "SLOT"],
 ["HTMLMetaElement", "META"], ["HTMLPreElement", "PRE"],
 ["HTMLLIElement", "LI"], ["HTMLUListElement", "UL"],
 ["HTMLOListElement", "OL"], ["HTMLDListElement", "DL"],
 ["HTMLBRElement", "BR"], ["HTMLHRElement", "HR"],
 ["HTMLTitleElement", "TITLE"], ["HTMLBaseElement", "BASE"],
 ["HTMLFieldSetElement", "FIELDSET"], ["HTMLLegendElement", "LEGEND"],
 ["HTMLOutputElement", "OUTPUT"], ["HTMLProgressElement", "PROGRESS"],
 ["HTMLMeterElement", "METER"], ["HTMLObjectElement", "OBJECT"],
 ["HTMLEmbedElement", "EMBED"], ["HTMLSourceElement", "SOURCE"],
 ["HTMLPictureElement", "PICTURE"], ["HTMLTimeElement", "TIME"],
 ["HTMLDataListElement", "DATALIST"], ["HTMLMenuElement", "MENU"],
 ["HTMLQuoteElement", "BLOCKQUOTE"], ["HTMLModElement", "DEL"],
 ["HTMLAreaElement", "AREA"], ["HTMLMapElement", "MAP"],
 ["HTMLTrackElement", "TRACK"], ["HTMLOptGroupElement", "OPTGROUP"],
 ["HTMLTableCaptionElement", "CAPTION"], ["HTMLTableColElement", "COL"]
].forEach(function (p) { domClass(p[0], tag(p[1])); });
domClass("HTMLHeadingElement", function (o) { return o.nodeType === 1 && /^H[1-6]$/.test(o.tagName); });
domClass("HTMLTableSectionElement", function (o) { return o.nodeType === 1 && /^T(HEAD|BODY|FOOT)$/.test(o.tagName); });
domClass("HTMLTableCellElement", function (o) { return o.nodeType === 1 && /^T[DH]$/.test(o.tagName); });
domClass("HTMLUnknownElement", function () { return false; });
domClass("SVGSVGElement", function (o) { return o.nodeType === 1 && o.localName === "svg"; });
domClass("SVGGraphicsElement", function (o) { return o.nodeType === 1 && o.namespaceURI === "http://www.w3.org/2000/svg"; });
domClass("MathMLElement", function () { return false; });
/* SVG className is an SVGAnimatedString in a browser; ours is a string. */
def("SVGAnimatedString", function SVGAnimatedString() { this.baseVal = ""; this.animVal = ""; });
/* Node lists are arrays here: accept them as NodeList/HTMLCollection. */
["NodeList", "HTMLCollection", "RadioNodeList"].forEach(function (n) {
	var C = function () { throw new TypeError("Illegal constructor"); };
	Object.defineProperty(C, "name", { value: n });
	Object.defineProperty(C, Symbol.hasInstance, { value: Array.isArray });
	C.prototype = Array.prototype;
	def(n, C);
});
/* NodeList/HTMLCollection.item() and namedItem() on the arrays that stand
 * in for them. */
Object.defineProperty(Array.prototype, "item", { configurable: true,
	writable: true, value: function (i) { return this[i >>> 0] === undefined ? null : this[i >>> 0]; } });
Object.defineProperty(Array.prototype, "namedItem", { configurable: true,
	writable: true, value: function (n) {
		for (var i = 0; i < this.length; i++)
			if (this[i] && (this[i].id === n ||
			    (this[i].getAttribute && this[i].getAttribute("name") === n)))
				return this[i];
		return null;
	} });

def("Option", function Option(text, value, defSel, sel) {
	var o = doc.createElement("option");
	if (text !== undefined) o.textContent = String(text);
	if (value !== undefined) o.setAttribute("value", String(value));
	if (defSel) o.setAttribute("selected", "");
	return o;
});
def("Audio", function Audio(src) {
	var a = doc.createElement("audio");
	if (src !== undefined) a.setAttribute("src", String(src));
	return a;
});

/* DOMTokenList over an attribute (classList), live: every call reads the
 * attribute again.  Numeric indexing goes through a Proxy. */
function tokens(el, attr) {
	function get() {
		var v = el.getAttribute(attr);
		return v ? String(v).split(/[ \t\n\f\r]+/).filter(Boolean) : [];
	}
	function set(list) { el.setAttribute(attr, list.join(" ")); }
	function check(t) {
		t = String(t);
		if (!t) throw new DOMException("The token provided must not be empty.", "SyntaxError");
		if (/\s/.test(t)) throw new DOMException("The token provided contains HTML space characters.", "InvalidCharacterError");
		return t;
	}
	var api = {
		item: function (i) { var l = get(); return i < l.length ? l[i] : null; },
		contains: function (t) { return get().indexOf(String(t)) >= 0; },
		add: function () {
			var l = get(), ch = false;
			for (var i = 0; i < arguments.length; i++) {
				var t = check(arguments[i]);
				if (l.indexOf(t) < 0) { l.push(t); ch = true; }
			}
			if (ch || !el.hasAttribute(attr)) set(l);
		},
		remove: function () {
			var l = get(), n = l.length, i;
			for (i = 0; i < arguments.length; i++) {
				var t = check(arguments[i]);
				l = l.filter(function (x) { return x !== t; });
			}
			if (l.length !== n) set(l);
		},
		toggle: function (t, force) {
			t = check(t);
			var has = get().indexOf(t) >= 0;
			var want = force === undefined ? !has : !!force;
			if (want && !has) api.add(t);
			else if (!want && has) api.remove(t);
			return want;
		},
		replace: function (a, b) {
			var l = get(), i = l.indexOf(check(a));
			b = check(b);
			if (i < 0) return false;
			if (l.indexOf(b) >= 0) l.splice(i, 1);
			else l[i] = b;
			set(l);
			return true;
		},
		supports: function () { return true; },
		forEach: function (f, t) { get().forEach(function (v, i) { f.call(t, v, i, proxy); }); },
		entries: function () { return get().entries(); },
		keys: function () { return get().keys(); },
		values: function () { return get().values(); },
		toString: function () { return el.getAttribute(attr) || ""; }
	};
	api[Symbol.iterator] = function () { return get()[Symbol.iterator](); };
	var proxy = new Proxy(api, {
		get: function (o, k) {
			if (k === "length") return get().length;
			if (k === "value") return el.getAttribute(attr) || "";
			if (typeof k === "string" && /^\d+$/.test(k)) {
				var l = get();
				return +k < l.length ? l[+k] : undefined;
			}
			return o[k];
		},
		set: function (o, k, v) {
			if (k === "value") { el.setAttribute(attr, String(v)); return true; }
			o[k] = v;
			return true;
		},
		has: function (o, k) {
			if (k === "length" || k === "value") return true;
			if (typeof k === "string" && /^\d+$/.test(k)) return +k < get().length;
			return k in o;
		}
	});
	return proxy;
}
domClass("DOMTokenList", function () { return false; });
def("__nb_tokens", tokens);

/* Attribute-reflecting element members the C hook does not answer. */
function reflect(name, attr, kind) {
	if (Object.getOwnPropertyDescriptor(nodeproto, name)) return;
	Object.defineProperty(nodeproto, name, { configurable: true,
		get: function () {
			if (this.nodeType !== 1) return undefined;
			if (kind === "bool") return this.hasAttribute(attr);
			var v = this.getAttribute(attr);
			return v === null ? "" : v;
		},
		set: function (v) {
			if (kind === "bool") {
				if (v) this.setAttribute(attr, "");
				else this.removeAttribute(attr);
			} else {
				this.setAttribute(attr, String(v));
			}
		} });
}
reflect("hidden", "hidden", "bool");
reflect("inert", "inert", "bool");
reflect("autofocus", "autofocus", "bool");
reflect("open", "open", "bool");
reflect("lang", "lang");
reflect("dir", "dir");
reflect("slot", "slot");
reflect("accessKey", "accesskey");
reflect("referrerPolicy", "referrerpolicy");
reflect("crossOrigin", "crossorigin");
reflect("download", "download");
reflect("target", "target");
reflect("integrity", "integrity");
reflect("htmlFor", "for");
Object.defineProperty(nodeproto, "tabIndex", { configurable: true,
	get: function () {
		var v = this.getAttribute && this.getAttribute("tabindex");
		if (v !== null && v !== undefined && !isNaN(parseInt(v, 10)))
			return parseInt(v, 10);
		return /^(A|BUTTON|INPUT|SELECT|TEXTAREA|IFRAME)$/.test(this.tagName) ? 0 : -1;
	},
	set: function (v) { this.setAttribute("tabindex", String(v | 0)); } });
Object.defineProperty(nodeproto, "isContentEditable", { configurable: true,
	get: function () { return false; } });
Object.defineProperty(nodeproto, "contentEditable", { configurable: true,
	get: function () { return this.getAttribute("contenteditable") || "inherit"; },
	set: function (v) { this.setAttribute("contenteditable", String(v)); } });
Object.defineProperty(nodeproto, "draggable", { configurable: true,
	get: function () { return this.getAttribute("draggable") === "true"; },
	set: function (v) { this.setAttribute("draggable", v ? "true" : "false"); } });
Object.defineProperty(nodeproto, "offsetParent", { configurable: true,
	get: function () {
		if (this.nodeType !== 1 || this === doc.body) return null;
		/* A fixed box has no offsetParent; positioned descendants use
		 * their nearest positioned ancestor.  Pankow's Popover relies
		 * on this to run its hidden measure path before positioning. */
		var self = g.getComputedStyle(this);
		if (self && self.position === "fixed") return null;
		for (var p = this.parentNode; p && p.nodeType === 1; p = p.parentNode) {
			if (p === doc.body || /^T[DH]$|^TABLE$/.test(p.tagName)) return p;
			var pos = g.getComputedStyle(p).position;
			if (pos && pos !== "static") return p;
		}
		return doc.body;
	} });
Object.defineProperty(nodeproto, "part", { configurable: true,
	get: function () { return tokens(this, "part"); } });
Object.assign(nodeproto, {
	getAnimations: function () { return []; },
	setPointerCapture: function () {},
	releasePointerCapture: function () {},
	hasPointerCapture: function () { return false; },
	requestFullscreen: function () { return Promise.reject(new DOMException("Fullscreen is not supported", "NotSupportedError")); },
	requestPointerLock: function () {},
	checkVisibility: function () {
		for (var e = this; e && e.nodeType === 1; e = e.parentNode) {
			var s = g.getComputedStyle(e);
			if (s.display === "none") return false;
		}
		return true;
	},
	attachInternals: function () {
		var el = this;
		return { form: null, states: new Set(), labels: [], validity: { valid: true },
			 validationMessage: "", willValidate: false, shadowRoot: null,
			 setFormValue: function () {}, setValidity: function () {},
			 checkValidity: function () { return true; },
			 reportValidity: function () { return true; },
			 get role() { return el.getAttribute("role"); },
			 set role(v) { el.setAttribute("role", v); } };
	},
	/* <dialog>: show/showModal/close toggle the open attribute. */
	show: function () { this.setAttribute("open", ""); },
	showModal: function () { this.setAttribute("open", ""); },
	close: function (rv) {
		if (!this.hasAttribute("open")) return;
		if (rv !== undefined) this.returnValue = String(rv);
		this.removeAttribute("open");
		this.dispatchEvent(new g.Event("close"));
	},
	showPopover: function () { this.setAttribute("data-nb-popover-open", ""); },
	hidePopover: function () { this.removeAttribute("data-nb-popover-open"); },
	togglePopover: function () { this.toggleAttribute("data-nb-popover-open"); },
	select: function () { inputSelectAll(this); },
	setSelectionRange: function (start, end, direction) { inputSetSelection(this, start, end, direction); },
	setRangeText: function (text, start, end, mode) { inputSetRangeText(this, text, start, end, mode); }
});
domClass("ElementInternals", function () { return false; });

/* Selection state for <input>/<textarea>.  The browser has no contenteditable
 * selection, but forms need a real selection for select()/execCommand("copy")
 * and the selectionStart/End APIs. */
var inputSelNode = null, inputSelStart = 0, inputSelEnd = 0,
    inputSelDirection = "none";
function isTextControl(el) {
	return !!el && el.nodeType === 1 && /^(INPUT|TEXTAREA)$/.test(el.tagName);
}
function inputValueOf(el) {
	var v = el.value;
	return v === undefined || v === null ? "" : String(v);
}
function inputConnected(el) {
	return !!el && el.isConnected !== false;
}
function inputSelectAll(el) {
	if (!isTextControl(el)) return;
	var v = inputValueOf(el);
	inputSelNode = el;
	inputSelStart = 0;
	inputSelEnd = v.length;
	inputSelDirection = "none";
}
function inputSetSelection(el, start, end, direction) {
	if (!isTextControl(el)) return;
	var v = inputValueOf(el), len = v.length;
	start = Math.max(0, Math.min(len, start | 0));
	end = Math.max(0, Math.min(len, end === undefined ? start : end | 0));
	inputSelNode = el;
	inputSelStart = Math.min(start, end);
	inputSelEnd = Math.max(start, end);
	inputSelDirection = direction === "backward" ? "backward" :
		direction === "forward" ? "forward" : "none";
}
function inputSetRangeText(el, text, start, end, mode) {
	if (!isTextControl(el)) return;
	var v = inputValueOf(el), len = v.length;
	text = String(text);
	if (start === undefined) { start = inputSelNode === el ? inputSelStart : 0; end = inputSelNode === el ? inputSelEnd : 0; }
	start = Math.max(0, Math.min(len, start | 0));
	end = Math.max(start, Math.min(len, end === undefined ? start : end | 0));
	var before = v.slice(0, start), after = v.slice(end), nv;
	if (mode === "select") { nv = before + text + after; }
	else if (mode === "before") { nv = text + v; start = 0; }
	else if (mode === "after") { nv = v + text; }
	else { nv = before + text + after; }
	el.value = nv;
	if (mode === "select") { inputSelNode = el; inputSelStart = start; inputSelEnd = start + text.length; }
	else { inputSelNode = el; inputSelStart = start + (mode === "before" ? text.length : 0); inputSelEnd = inputSelStart; }
}
function inputSelectedText() {
	if (!inputSelNode || !isTextControl(inputSelNode) || !inputConnected(inputSelNode))
		return null;
	var v = inputValueOf(inputSelNode);
	var s = Math.max(0, Math.min(v.length, inputSelStart));
	var e = Math.max(s, Math.min(v.length, inputSelEnd));
	return v.slice(s, e);
}
function inputReplaceSelection(text) {
	if (!inputSelNode || !isTextControl(inputSelNode) || !inputConnected(inputSelNode))
		return false;
	if (inputSelNode.getAttribute("readonly") !== null || inputSelNode.disabled)
		return false;
	var v = inputValueOf(inputSelNode);
	var s = Math.max(0, Math.min(v.length, inputSelStart));
	var e = Math.max(s, Math.min(v.length, inputSelEnd));
	inputSelNode.value = v.slice(0, s) + String(text) + v.slice(e);
	inputSelStart = inputSelEnd = s + String(text).length;
	inputSelNode.dispatchEvent(new g.Event("input", { bubbles: true }));
	return true;
}
Object.defineProperties(nodeproto, {
	selectionStart: { configurable: true, get: function () {
		if (!isTextControl(this)) return undefined;
		if (inputSelNode === this) return inputSelStart;
		return inputValueOf(this).length;
	}, set: function (v) {
		if (!isTextControl(this)) return;
		inputSetSelection(this, v, v, "none");
	} },
	selectionEnd: { configurable: true, get: function () {
		if (!isTextControl(this)) return undefined;
		if (inputSelNode === this) return inputSelEnd;
		return inputValueOf(this).length;
	}, set: function (v) {
		if (!isTextControl(this)) return;
		inputSetSelection(this, inputSelNode === this ? inputSelStart : 0, v, "none");
	} },
	selectionDirection: { configurable: true, get: function () {
		return inputSelNode === this ? inputSelDirection : "none";
	}, set: function (v) {
		inputSelDirection = v === "backward" || v === "forward" ? v : "none";
	} }
});

/* Geometry. */
function DOMRectReadOnly(x, y, w, h) {
	this.x = +x || 0; this.y = +y || 0;
	this.width = +w || 0; this.height = +h || 0;
}
Object.defineProperties(DOMRectReadOnly.prototype, {
	top: { get: function () { return Math.min(this.y, this.y + this.height); } },
	left: { get: function () { return Math.min(this.x, this.x + this.width); } },
	bottom: { get: function () { return Math.max(this.y, this.y + this.height); } },
	right: { get: function () { return Math.max(this.x, this.x + this.width); } }
});
DOMRectReadOnly.prototype.toJSON = function () {
	return { x: this.x, y: this.y, width: this.width, height: this.height,
		 top: this.top, left: this.left, bottom: this.bottom, right: this.right };
};
DOMRectReadOnly.fromRect = function (r) {
	r = r || {};
	return new this(r.x, r.y, r.width, r.height);
};
function DOMRect(x, y, w, h) { DOMRectReadOnly.call(this, x, y, w, h); }
DOMRect.prototype = Object.create(DOMRectReadOnly.prototype);
DOMRect.prototype.constructor = DOMRect;
DOMRect.fromRect = DOMRectReadOnly.fromRect;
def("DOMRectReadOnly", DOMRectReadOnly);
def("DOMRect", DOMRect);
function DOMPoint(x, y, z, w) { this.x = +x || 0; this.y = +y || 0; this.z = +z || 0; this.w = w === undefined ? 1 : +w; }
DOMPoint.fromPoint = function (p) { p = p || {}; return new DOMPoint(p.x, p.y, p.z, p.w); };
def("DOMPoint", DOMPoint);
def("DOMPointReadOnly", DOMPoint);
/* 2D affine matrices only (a..f); enough for parsing a translate. */
function DOMMatrix(init) {
	var m = [1, 0, 0, 1, 0, 0];
	if (Array.isArray(init) && init.length >= 6) m = init.slice(0, 6).map(Number);
	else if (typeof init === "string") {
		var t = /matrix\(([^)]*)\)/.exec(init), tr = /translate\(([^,)]*)(?:,([^)]*))?\)/.exec(init);
		if (t) m = t[1].split(",").map(parseFloat);
		else if (tr) { m[4] = parseFloat(tr[1]) || 0; m[5] = parseFloat(tr[2]) || 0; }
	}
	this.a = m[0]; this.b = m[1]; this.c = m[2]; this.d = m[3]; this.e = m[4]; this.f = m[5];
	this.m11 = this.a; this.m12 = this.b; this.m21 = this.c; this.m22 = this.d;
	this.m41 = this.e; this.m42 = this.f; this.is2D = true;
}
Object.defineProperty(DOMMatrix.prototype, "isIdentity", { get: function () {
	return this.a === 1 && !this.b && !this.c && this.d === 1 && !this.e && !this.f; } });
DOMMatrix.prototype.multiply = function (o) {
	return new DOMMatrix([this.a * o.a + this.c * o.b, this.b * o.a + this.d * o.b,
		this.a * o.c + this.c * o.d, this.b * o.c + this.d * o.d,
		this.a * o.e + this.c * o.f + this.e, this.b * o.e + this.d * o.f + this.f]);
};
DOMMatrix.prototype.translate = function (x, y) {
	return this.multiply(new DOMMatrix([1, 0, 0, 1, +x || 0, +y || 0]));
};
DOMMatrix.prototype.scale = function (sx, sy) {
	sx = sx === undefined ? 1 : +sx;
	return this.multiply(new DOMMatrix([sx, 0, 0, sy === undefined ? sx : +sy, 0, 0]));
};
DOMMatrix.prototype.inverse = function () {
	var det = this.a * this.d - this.b * this.c;
	if (!det) return new DOMMatrix([NaN, NaN, NaN, NaN, NaN, NaN]);
	return new DOMMatrix([this.d / det, -this.b / det, -this.c / det, this.a / det,
		(this.c * this.f - this.d * this.e) / det, (this.b * this.e - this.a * this.f) / det]);
};
DOMMatrix.prototype.transformPoint = function (p) {
	p = p || {};
	return new DOMPoint(this.a * (p.x || 0) + this.c * (p.y || 0) + this.e,
			    this.b * (p.x || 0) + this.d * (p.y || 0) + this.f);
};
DOMMatrix.prototype.toString = function () {
	return "matrix(" + [this.a, this.b, this.c, this.d, this.e, this.f].join(", ") + ")";
};
def("DOMMatrix", DOMMatrix);
def("DOMMatrixReadOnly", DOMMatrix);
def("WebKitCSSMatrix", DOMMatrix);

/* Selection and Range: nothing is ever selected.  A Range remembers its
 * boundary points so code that builds one and reads it back works. */
function Range() {
	this.startContainer = this.endContainer = doc;
	this.startOffset = this.endOffset = 0;
	this.collapsed = true;
	this.commonAncestorContainer = doc;
}
Range.prototype = {
	constructor: Range,
	setStart: function (n, o) { this.startContainer = n; this.startOffset = o; this.commonAncestorContainer = n; },
	setEnd: function (n, o) { this.endContainer = n; this.endOffset = o; this.collapsed = n === this.startContainer && o === this.startOffset; },
	setStartBefore: function (n) { this.setStart(n.parentNode, 0); },
	setStartAfter: function (n) { this.setStart(n.parentNode, 0); },
	setEndBefore: function (n) { this.setEnd(n.parentNode, 0); },
	setEndAfter: function (n) { this.setEnd(n.parentNode, 0); },
	selectNode: function (n) { this.setStart(n, 0); this.setEnd(n, 0); },
	selectNodeContents: function (n) { this.setStart(n, 0); this.setEnd(n, n.childNodes ? n.childNodes.length : 0); },
	collapse: function (toStart) {
		if (toStart) { this.endContainer = this.startContainer; this.endOffset = this.startOffset; }
		else { this.startContainer = this.endContainer; this.startOffset = this.endOffset; }
		this.collapsed = true;
	},
	cloneRange: function () { var r = new Range(); Object.assign(r, this); return r; },
	cloneContents: function () { return doc.createDocumentFragment(); },
	extractContents: function () { return doc.createDocumentFragment(); },
	deleteContents: function () {},
	insertNode: function (n) {
		var c = this.startContainer;
		if (c && c.nodeType === 1) c.insertBefore(n, c.childNodes[this.startOffset] || null);
		else if (c && c.parentNode) c.parentNode.insertBefore(n, c.nextSibling);
	},
	surroundContents: function (n) { this.insertNode(n); },
	createContextualFragment: function (html) {
		var tmp = doc.createElement("div"), frag = doc.createDocumentFragment();
		tmp.innerHTML = html;
		while (tmp.firstChild) frag.appendChild(tmp.firstChild);
		return frag;
	},
	getBoundingClientRect: function () {
		var n = this.startContainer;
		if (n && n.nodeType !== 1) n = n.parentNode;
		return n && n.getBoundingClientRect ? n.getBoundingClientRect() : new DOMRect();
	},
	getClientRects: function () { return [this.getBoundingClientRect()]; },
	compareBoundaryPoints: function () { return 0; },
	comparePoint: function () { return 0; },
	isPointInRange: function () { return false; },
	intersectsNode: function () { return false; },
	detach: function () {},
	toString: function () { return ""; }
};
["START_TO_START", "START_TO_END", "END_TO_END", "END_TO_START"].forEach(
	function (k, i) { Range[k] = i; });
def("Range", Range);
def("StaticRange", Range);
def("AbstractRange", Range);
doc.createRange = function () { return new Range(); };
var selection = {
	anchorNode: null, anchorOffset: 0, focusNode: null, focusOffset: 0,
	isCollapsed: true, rangeCount: 0, type: "None", direction: "none",
	getRangeAt: function () { throw new DOMException("No range", "IndexSizeError"); },
	addRange: function () {}, removeRange: function () {},
	removeAllRanges: function () {}, empty: function () {},
	collapse: function () {}, collapseToStart: function () {},
	collapseToEnd: function () {}, extend: function () {},
	selectAllChildren: function () {}, setBaseAndExtent: function () {},
	deleteFromDocument: function () {}, containsNode: function () { return false; },
	modify: function () {}, toString: function () { return ""; }
};
function Selection() { throw new TypeError("Illegal constructor"); }
Selection.prototype = selection;
def("Selection", Selection);
def("getSelection", function () { return selection; });
doc.getSelection = g.getSelection;

/* Node members. */
Object.assign(nodeproto, {
	hasAttributes: function () {
		var a = this.attributes;
		return !!(a && a.length);
	},
	isEqualNode: function (o) {
		var a, b, i, x, y;
		if (!o || o.nodeType !== this.nodeType || o.nodeName !== this.nodeName)
			return false;
		if (this.nodeType !== 1)
			return this.nodeValue === o.nodeValue;
		a = this.attributes || []; b = o.attributes || [];
		if (a.length !== b.length) return false;
		for (i = 0; i < a.length; i++)
			if (o.getAttribute(a[i].name) !== a[i].value) return false;
		x = this.firstChild; y = o.firstChild;
		while (x && y) {
			if (!x.isEqualNode(y)) return false;
			x = x.nextSibling; y = y.nextSibling;
		}
		return !x && !y;
	},
	lookupNamespaceURI: function () { return null; },
	lookupPrefix: function () { return null; },
	isDefaultNamespace: function (ns) { return !ns; }
});

/* Document members. */
doc.domain = g.location.hostname;
if (!doc.location) doc.location = g.location;
if (!doc.defaultView) doc.defaultView = g;
Object.defineProperty(doc, "firstElementChild", { configurable: true,
	get: function () { return doc.documentElement; } });
Object.defineProperty(doc, "lastElementChild", { configurable: true,
	get: function () { return doc.documentElement; } });
Object.defineProperty(doc, "childElementCount", { configurable: true,
	get: function () { return doc.documentElement ? 1 : 0; } });
if (!("children" in doc))
	Object.defineProperty(doc, "children", { configurable: true,
		get: function () { return doc.documentElement ? [doc.documentElement] : []; } });
doc.execCommand = function (command, showUI, value) {
	var cmd = String(command || "").toLowerCase();
	if (cmd === "copy" || cmd === "cut") {
		var text = inputSelectedText();
		if (text === null) return false;
		if (!clipboardWrite(text)) return false;
		if (cmd === "cut" && !inputReplaceSelection("")) {
			/* copy still succeeded; cut on a read-only field is a no-op */
		}
		return true;
	}
	if (cmd === "paste") {
		if (!inputSelNode || !isTextControl(inputSelNode) || !inputConnected(inputSelNode))
			return false;
		return inputReplaceSelection(clipboardRead());
	}
	if (cmd === "selectall") {
		var el = doc.activeElement;
		if (isTextControl(el)) { inputSelectAll(el); return true; }
		return false;
	}
	if (cmd === "delete") {
		return inputSelectedText() === null ? false : inputReplaceSelection("");
	}
	return false;
};
doc.queryCommandSupported = function (command) {
	return /^(copy|cut|paste|selectall|delete)$/.test(String(command || "").toLowerCase());
};
doc.queryCommandEnabled = function (command) {
	var cmd = String(command || "").toLowerCase();
	if (cmd === "copy" || cmd === "cut" || cmd === "paste" || cmd === "delete")
		return !!inputSelNode && inputConnected(inputSelNode);
	if (cmd === "selectall") return true;
	return false;
};
doc.queryCommandState = function () { return false; };
doc.elementFromPoint = function () { return doc.body || null; };
doc.elementsFromPoint = function () { return doc.body ? [doc.body, doc.documentElement] : []; };
doc.caretRangeFromPoint = function () { return null; };
doc.importNode = function (n, deep) { return n.cloneNode(!!deep); };
doc.adoptNode = function (n) { if (n.parentNode) n.parentNode.removeChild(n); return n; };
doc.fullscreenEnabled = false;
doc.fullscreenElement = null;
doc.pictureInPictureEnabled = false;
doc.pointerLockElement = null;
doc.exitFullscreen = function () { return Promise.resolve(); };
doc.exitPointerLock = function () {};
doc.hasStorageAccess = function () { return Promise.resolve(true); };
doc.requestStorageAccess = function () { return Promise.resolve(); };
doc.timeline = { get currentTime() { return g.performance.now(); } };
doc.fonts = doc.fonts || undefined;
doc.lastModified = new Date().toUTCString();
doc.designMode = "off";
doc.open = function () { return doc; };
doc.close = function () {};
Object.defineProperty(doc, "scrollingElement", { configurable: true,
	get: function () { return doc.documentElement; } });
/* document.write after parsing: the markup goes where the running
 * classic script is (or the end of <body>), parsed as a fragment. */
doc.write = function () {
	var html = Array.prototype.join.call(arguments, ""), cs = doc.currentScript,
	    tmp = doc.createElement("div"), parent, ref;
	tmp.innerHTML = html;
	if (cs && cs.parentNode) { parent = cs.parentNode; ref = cs.nextSibling; }
	else { parent = doc.body || doc.documentElement; ref = null; }
	if (!parent) return;
	while (tmp.firstChild) parent.insertBefore(tmp.firstChild, ref);
};
doc.writeln = function () {
	doc.write(Array.prototype.join.call(arguments, "") + "\n");
};
/* document.styleSheets: one sheet per <style>/<link rel=stylesheet>.
 * insertRule() appends to a <style> element's text. */
function CSSStyleSheet(owner) {
	this.ownerNode = owner || null;
	this.href = owner && owner.tagName === "LINK" ? owner.href : null;
	this.disabled = false;
	this.media = { mediaText: owner && owner.getAttribute("media") || "", length: 0 };
	this.cssRules = [];
	this.type = "text/css";
}
CSSStyleSheet.prototype.insertRule = function (rule, index) {
	var o = this.ownerNode;
	index = index === undefined ? this.cssRules.length : index | 0;
	this.cssRules.splice(index, 0, { cssText: String(rule) });
	if (o && o.tagName === "STYLE")
		o.appendChild(doc.createTextNode("\n" + rule));
	return index;
};
CSSStyleSheet.prototype.deleteRule = function (i) { this.cssRules.splice(i, 1); };
CSSStyleSheet.prototype.addRule = function (sel, body, i) {
	return this.insertRule(sel + "{" + body + "}", i);
};
Object.defineProperty(CSSStyleSheet.prototype, "rules", { get: function () { return this.cssRules; } });
def("CSSStyleSheet", CSSStyleSheet);
def("StyleSheet", CSSStyleSheet);
def("CSSRule", function CSSRule() {});
def("CSSStyleRule", function CSSStyleRule() {});
def("CSSMediaRule", function CSSMediaRule() {});
domClass("CSSStyleDeclaration", function (o) { return o !== null && typeof o === "object" && "cssText" in o; });
var sheetCache = new Map();
Object.defineProperty(doc, "styleSheets", { configurable: true, get: function () {
	var l = doc.querySelectorAll("style, link[rel~=stylesheet]"), out = [], i, s;
	for (i = 0; i < l.length; i++) {
		s = sheetCache.get(l[i]);
		if (!s) { s = new CSSStyleSheet(l[i]); sheetCache.set(l[i], s); }
		out.push(s);
	}
	return out;
} });
nodeproto.sheet = undefined;
Object.defineProperty(nodeproto, "sheet", { configurable: true, get: function () {
	if (this.tagName !== "STYLE" && this.tagName !== "LINK") return undefined;
	var s = sheetCache.get(this);
	if (!s) { s = new CSSStyleSheet(this); sheetCache.set(this, s); }
	return s;
} });

/* <head> always exists in a parsed HTML document. */
if (!doc.head && doc.documentElement && doc.documentElement.nodeType === 1 &&
    doc.documentElement.tagName === "HTML") {
	var head = doc.createElement("head");
	doc.documentElement.insertBefore(head, doc.documentElement.firstChild);
	try { doc.head = head; } catch (e) {}
}

/* Messaging: postMessage to this window, MessageChannel and
 * BroadcastChannel deliver asynchronously in this one realm (React's
 * scheduler and many setImmediate shims post to themselves). */
function fireMessage(target, data, source) {
	later(function () {
		var e = new g.MessageEvent("message", { data: data });
		e.origin = g.location.origin;
		e.source = source || null;
		e.ports = [];
		if (target === g) { g.dispatchEvent(e); return; }
		if (typeof target.onmessage === "function") target.onmessage(e);
		(target._l || []).slice().forEach(function (f) {
			if (typeof f === "function") f.call(target, e);
			else if (f && f.handleEvent) f.handleEvent(e);
		});
	});
}
g.postMessage = function (data) { fireMessage(g, data, g); };
function MessagePort() { this._l = []; this.onmessage = null; this._peer = null; }
MessagePort.prototype = {
	postMessage: function (d) { if (this._peer) fireMessage(this._peer, d, null); },
	start: function () {}, close: function () { this._peer = null; },
	addEventListener: function (t, f) { if (t === "message") this._l.push(f); },
	removeEventListener: function (t, f) { this._l = this._l.filter(function (x) { return x !== f; }); },
	dispatchEvent: function () { return true; }
};
function MessageChannel() {
	this.port1 = new MessagePort();
	this.port2 = new MessagePort();
	this.port1._peer = this.port2;
	this.port2._peer = this.port1;
}
def("MessagePort", MessagePort);
def("MessageChannel", MessageChannel);
var bcs = [];
function BroadcastChannel(name) {
	this.name = String(name); this._l = []; this.onmessage = null;
	bcs.push(this);
}
BroadcastChannel.prototype = {
	postMessage: function (d) {
		var self = this;
		bcs.forEach(function (c) { if (c !== self && c.name === self.name) fireMessage(c, d, null); });
	},
	close: function () { var self = this; bcs = bcs.filter(function (c) { return c !== self; }); },
	addEventListener: MessagePort.prototype.addEventListener,
	removeEventListener: MessagePort.prototype.removeEventListener,
	dispatchEvent: function () { return true; }
};
def("BroadcastChannel", BroadcastChannel);

/* Sockets cannot connect: they fail like an unreachable server. */
function failing(name, protoState) {
	var F = function (url) {
		var self = this;
		this.url = String(url);
		this.readyState = 0;
		this._l = {};
		later(function () {
			self.readyState = protoState;
			["error", "close"].forEach(function (t) {
				var e = new g.Event(t);
				if (t === "close") { e.code = 1006; e.reason = ""; e.wasClean = false; }
				if (typeof self["on" + t] === "function") self["on" + t](e);
				(self._l[t] || []).forEach(function (f) { f.call(self, e); });
			});
		});
	};
	F.prototype = {
		send: function () {}, close: function () { this.readyState = protoState; },
		addEventListener: function (t, f) { (this._l[t] = this._l[t] || []).push(f); },
		removeEventListener: function (t, f) { this._l[t] = (this._l[t] || []).filter(function (x) { return x !== f; }); },
		dispatchEvent: function () { return true; }
	};
	F.CONNECTING = 0; F.OPEN = 1; F.CLOSING = 2; F.CLOSED = 3;
	def(name, F);
}
failing("WebSocket", 3);
failing("EventSource", 2);
g.EventSource.CLOSED = 2;
def("Notification", Object.assign(function Notification() {
	throw new TypeError("Notifications are not supported");
}, { permission: "denied", requestPermission: function (cb) {
	if (typeof cb === "function") cb("denied");
	return Promise.resolve("denied");
} }));
/* IndexedDB exists but cannot open a database, like a browser whose storage
 * is blocked: open()/deleteDatabase() requests fail asynchronously with an
 * UnknownError, which libraries treat as "no persistent cache" (FAZ's push
 * loader read the bare global and threw a ReferenceError). */
function IDBRequest() {
	this.readyState = "pending"; this.result = undefined; this.error = null;
	this.onsuccess = this.onerror = this.onblocked = this.onupgradeneeded = null;
	this._l = {};
}
IDBRequest.prototype = {
	addEventListener: function (t, f) { (this._l[t] = this._l[t] || []).push(f); },
	removeEventListener: function (t, f) { this._l[t] = (this._l[t] || []).filter(function (x) { return x !== f; }); },
	dispatchEvent: function () { return true; }
};
function idbFail() {
	var r = new IDBRequest();
	later(function () {
		var e = new g.Event("error");
		r.readyState = "done";
		r.error = new Error("The operation failed for reasons unrelated to the database itself");
		r.error.name = "UnknownError";
		try { Object.defineProperty(e, "target", { value: r }); } catch (x) {}
		if (typeof r.onerror === "function") r.onerror(e);
		(r._l.error || []).forEach(function (f) { f.call(r, e); });
	});
	return r;
}
def("IDBRequest", IDBRequest);
def("IDBOpenDBRequest", IDBRequest);
def("IDBFactory", function IDBFactory() { throw new TypeError("Illegal constructor"); });
def("indexedDB", { open: idbFail, deleteDatabase: idbFail,
	databases: function () { return Promise.resolve([]); },
	cmp: function (a, b) { return a < b ? -1 : a > b ? 1 : 0; } });
def("reportError", function (e) { con.error(e); });
/* Page scrolling: the browser owns the page scroll offset, scripts query
 * and move it through window.scrollTo / scrollY / scrollIntoView (Vue
 * Router's scrollBehavior and Pankow's sidebar anchors use these). */
function __page_scroll_y() {
	return typeof g.__nb_scroll_get === "function" ? g.__nb_scroll_get() : 0;
}
function __page_scroll_parse(a, b) {
	if (typeof a === "object" && a !== null)
		return a.top !== undefined && a.top !== null ? +a.top : null;
	return b !== undefined ? +b : null;
}
function __page_scroll_to(a, b) {
	var y = __page_scroll_parse(a, b);

	if (y !== null && !isNaN(y) && typeof g.__nb_scroll_set === "function")
		g.__nb_scroll_set(Math.max(0, Math.round(y)));
}
function __page_scroll_by(a, b) {
	var y = __page_scroll_parse(a, b);

	if (y !== null && !isNaN(y))
		__page_scroll_to(null, __page_scroll_y() + y);
}
g.scrollTo = __page_scroll_to;
g.scroll = __page_scroll_to;
g.scrollBy = __page_scroll_by;
try {
	Object.defineProperty(g, "scrollY", { configurable: true, enumerable: true,
		get: __page_scroll_y });
	Object.defineProperty(g, "pageYOffset", { configurable: true, enumerable: true,
		get: __page_scroll_y });
} catch (e) {}
def("scroll", g.scrollTo);
def("visualViewport", { width: g.innerWidth, height: g.innerHeight, scale: 1,
	offsetLeft: 0, offsetTop: 0, pageLeft: 0, pageTop: 0,
	addEventListener: function () {}, removeEventListener: function () {} });
function ImageData(a, b, c) {
	if (typeof a === "number") { this.width = a; this.height = b; this.data = new Uint8ClampedArray(a * b * 4); }
	else { this.data = a; this.width = b; this.height = c || (a.length / 4 / b); }
}
def("ImageData", ImageData);
def("Path2D", function Path2D() {});
def("createImageBitmap", function () { return Promise.reject(new DOMException("not supported", "InvalidStateError")); });
["Storage", "History", "Location", "Navigator", "Screen", "MediaQueryList",
 "NamedNodeMap"].forEach(function (n) {
	var F = function () { throw new TypeError("Illegal constructor"); };
	Object.defineProperty(F, "name", { value: n });
	def(n, F);
});
Object.defineProperty(g.Storage, Symbol.hasInstance, { value: function (o) {
	return o === g.localStorage || o === g.sessionStorage; } });
Object.defineProperty(g.Location, Symbol.hasInstance, { value: function (o) { return o === g.location; } });
Object.defineProperty(g.History, Symbol.hasInstance, { value: function (o) { return o === g.history; } });
Object.defineProperty(g.Navigator, Symbol.hasInstance, { value: function (o) { return o === g.navigator; } });
if (!g.navigator.userAgentData)
	g.navigator.userAgentData = { brands: [], mobile: false, platform: "",
		getHighEntropyValues: function () { return Promise.resolve({ brands: [], mobile: false, platform: "" }); },
		toJSON: function () { return { brands: [], mobile: false, platform: "" }; } };
if (!g.navigator.permissions)
	g.navigator.permissions = { query: function () {
		return Promise.resolve({ state: "prompt", onchange: null,
			addEventListener: function () {}, removeEventListener: function () {} }); } };
if (!g.navigator.mediaDevices)
	g.navigator.mediaDevices = undefined;
g.navigator.vibrate = g.navigator.vibrate || function () { return false; };
g.navigator.share = g.navigator.share || undefined;
g.navigator.canShare = g.navigator.canShare || function () { return false; };
g.navigator.getGamepads = g.navigator.getGamepads || function () { return []; };

/* element.attributes: a live NamedNodeMap over the C snapshot. */
function attrMap(el) {
	function raw() { return el.__nb_rawattrs || []; }
	var api = {
		item: function (i) { return raw()[i] || null; },
		getNamedItem: function (n) {
			var r = raw(), i;
			n = String(n).toLowerCase();
			for (i = 0; i < r.length; i++) if (r[i].name === n) return r[i];
			return null;
		},
		getNamedItemNS: function (ns, n) { return api.getNamedItem(n); },
		removeNamedItem: function (n) {
			var a = api.getNamedItem(n);
			if (!a) throw new DOMException("Not found", "NotFoundError");
			el.removeAttribute(a.name);
			return a;
		},
		removeNamedItemNS: function (ns, n) { return api.removeNamedItem(n); },
		setNamedItem: function (a) {
			var old = api.getNamedItem(a.name);
			el.setAttribute(a.name, a.value);
			return old;
		}
	};
	api.setNamedItemNS = api.setNamedItem;
	api[Symbol.iterator] = function () { return Array.prototype.slice.call(raw())[Symbol.iterator](); };
	return new Proxy(api, {
		get: function (o, k) {
			if (k === "length") return raw().length;
			if (typeof k === "string" && /^\d+$/.test(k)) return raw()[+k];
			if (k in o) return o[k];
			if (typeof k === "string") return api.getNamedItem(k) || undefined;
			return undefined;
		},
		has: function (o, k) {
			if (k === "length") return true;
			if (typeof k === "string" && /^\d+$/.test(k)) return +k < raw().length;
			return k in o;
		},
		ownKeys: function () {
			var r = raw(), out = [], i;
			for (i = 0; i < r.length; i++) out.push(String(i));
			return out;
		},
		getOwnPropertyDescriptor: function (o, k) {
			if (typeof k === "string" && /^\d+$/.test(k) && +k < raw().length)
				return { value: raw()[+k], enumerable: true, configurable: true };
			return undefined;
		}
	});
}
def("__nb_attrs", attrMap);
Object.assign(nodeproto, {
	getAttributeNode: function (n) {
		return this.attributes.getNamedItem(n);
	},
	removeAttributeNode: function (a) {
		if (a && a.name) this.removeAttribute(a.name);
		return a;
	},
	setAttributeNode: function (a) {
		var old = this.getAttributeNode(a.name);
		this.setAttribute(a.name, a.value);
		return old;
	}
});
nodeproto.setAttributeNodeNS = nodeproto.setAttributeNode;

/* ---- Streams ----
 * A small WHATWG Streams implementation: ReadableStream (start/pull/cancel
 * sources, readers, async iteration, tee, pipeTo/pipeThrough, from()),
 * WritableStream, TransformStream and the text encoder/decoder streams.
 * Queuing is unbounded (desiredSize stays 1) and there are no byte
 * streams; enough for Next.js' RSC payload and fetch() response bodies. */
(function () {
	var P = NativePromise;

	function ReadableStream(src, strategy) {
		var self = this;
		src = src || {};
		this._q = [];
		this._state = "readable";
		this._err = undefined;
		this._waits = [];
		this._src = src;
		this._pulling = false;
		this.locked = false;
		this._ctl = {
			desiredSize: 1,
			enqueue: function (c) {
				if (self._state !== "readable") return;
				if (self._waits.length) self._waits.shift().res({ value: c, done: false });
				else self._q.push(c);
			},
			close: function () {
				if (self._state !== "readable") return;
				self._state = "closed";
				if (!self._q.length) self._flush();
			},
			error: function (e) {
				if (self._state !== "readable") return;
				self._state = "errored";
				self._err = e;
				self._q = [];
				self._flush();
			}
		};
		var started = P.resolve(typeof src.start === "function" ?
			src.start(this._ctl) : undefined);
		this._started = started.then(function () { self._pull(); },
			function (e) { self._ctl.error(e); });
	}
	ReadableStream.prototype._flush = function () {
		var w = this._waits;
		this._waits = [];
		for (var i = 0; i < w.length; i++) {
			if (this._state === "errored") w[i].rej(this._err);
			else w[i].res({ value: undefined, done: true });
		}
	};
	ReadableStream.prototype._pull = function () {
		var self = this;
		if (this._pulling || this._state !== "readable" ||
		    typeof this._src.pull !== "function" ||
		    (this._q.length && !this._waits.length))
			return;
		this._pulling = true;
		P.resolve().then(function () { return self._src.pull(self._ctl); })
			.then(function () {
				self._pulling = false;
				if (self._waits.length) self._pull();
			}, function (e) { self._pulling = false; self._ctl.error(e); });
	};
	ReadableStream.prototype._read = function () {
		var self = this;
		if (this._q.length) {
			var v = this._q.shift();
			if (!this._q.length && this._state === "closed") this._flush();
			else this._pull();
			return P.resolve({ value: v, done: false });
		}
		if (this._state === "closed") return P.resolve({ value: undefined, done: true });
		if (this._state === "errored") return P.reject(this._err);
		return new P(function (res, rej) {
			self._waits.push({ res: res, rej: rej });
			self._started.then(function () { self._pull(); });
		});
	};
	ReadableStream.prototype.getReader = function (opt) {
		var self = this;
		if (this.locked) throw new TypeError("ReadableStream is locked");
		this.locked = true;
		var closed = new P(function (res, rej) { self._closedRes = res; self._closedRej = rej; });
		return {
			closed: closed,
			read: function () {
				return self._read().then(function (r) {
					if (r.done && self._closedRes) self._closedRes();
					return r;
				});
			},
			releaseLock: function () { self.locked = false; },
			cancel: function (r) { return self.cancel(r, true); }
		};
	};
	ReadableStream.prototype.cancel = function (reason, own) {
		if (this.locked && !own) return P.reject(new TypeError("ReadableStream is locked"));
		this._q = [];
		if (this._state === "readable") {
			this._state = "closed";
			this._flush();
		}
		return P.resolve(typeof this._src.cancel === "function" ?
			this._src.cancel(reason) : undefined).then(function () {});
	};
	ReadableStream.prototype[Symbol.asyncIterator] = function () {
		var r = this.getReader();
		return {
			next: function () { return r.read(); },
			return: function () { r.releaseLock(); return P.resolve({ done: true, value: undefined }); },
			[Symbol.asyncIterator]: function () { return this; }
		};
	};
	ReadableStream.prototype.values = ReadableStream.prototype[Symbol.asyncIterator];
	ReadableStream.prototype.tee = function () {
		var r = this.getReader(), a, b, ca, cb;
		function pump() {
			return r.read().then(function (x) {
				if (x.done) { ca.close(); cb.close(); return; }
				ca.enqueue(x.value); cb.enqueue(x.value);
				return pump();
			}, function (e) { ca.error(e); cb.error(e); });
		}
		a = new ReadableStream({ start: function (c) { ca = c; } });
		b = new ReadableStream({ start: function (c) { cb = c; } });
		pump();
		return [a, b];
	};
	ReadableStream.prototype.pipeTo = function (ws, opt) {
		var r = this.getReader(), w = ws.getWriter();
		opt = opt || {};
		function step() {
			return r.read().then(function (x) {
				if (x.done) return opt.preventClose ? undefined : w.close();
				return w.write(x.value).then(step);
			});
		}
		return step().then(function () { r.releaseLock(); w.releaseLock(); },
			function (e) {
				if (!opt.preventAbort) w.abort(e);
				throw e;
			});
	};
	ReadableStream.prototype.pipeThrough = function (t, opt) {
		this.pipeTo(t.writable, opt).catch(function () {});
		return t.readable;
	};
	ReadableStream.from = function (it) {
		var iter = it[Symbol.asyncIterator] ? it[Symbol.asyncIterator]() :
			it[Symbol.iterator]();
		return new ReadableStream({
			pull: function (c) {
				return P.resolve(iter.next()).then(function (x) {
					if (x.done) c.close();
					else c.enqueue(x.value);
				});
			}
		});
	};

	function WritableStream(sink) {
		sink = sink || {};
		var self = this;
		this._sink = sink;
		this._chain = P.resolve(typeof sink.start === "function" ?
			sink.start({ error: function (e) { self._err = e; } }) : undefined);
		this.locked = false;
	}
	WritableStream.prototype.getWriter = function () {
		var self = this, s = this._sink;
		if (this.locked) throw new TypeError("WritableStream is locked");
		this.locked = true;
		var closedRes, closed = new P(function (res) { closedRes = res; });
		function q(f) {
			self._chain = self._chain.then(function () {
				if (self._err) throw self._err;
				return f();
			});
			return self._chain;
		}
		return {
			desiredSize: 1,
			ready: P.resolve(),
			closed: closed,
			write: function (c) {
				return q(function () {
					return typeof s.write === "function" ?
						s.write(c, { error: function (e) { self._err = e; } }) : undefined;
				});
			},
			close: function () {
				return q(function () {
					return typeof s.close === "function" ? s.close() : undefined;
				}).then(function () { closedRes(); });
			},
			abort: function (r) {
				self._err = r || new Error("aborted");
				return P.resolve(typeof s.abort === "function" ? s.abort(r) : undefined);
			},
			releaseLock: function () { self.locked = false; }
		};
	};
	WritableStream.prototype.close = function () {
		var w = this.getWriter(), p = w.close();
		w.releaseLock();
		return p;
	};
	WritableStream.prototype.abort = function (r) {
		this._err = r || new Error("aborted");
		return P.resolve();
	};

	function TransformStream(tr) {
		tr = tr || {};
		var rc, self = this;
		this.readable = new ReadableStream({ start: function (c) { rc = c; } });
		var ctl = {
			desiredSize: 1,
			enqueue: function (c) { rc.enqueue(c); },
			error: function (e) { rc.error(e); },
			terminate: function () { rc.close(); }
		};
		if (typeof tr.start === "function") tr.start(ctl);
		this.writable = new WritableStream({
			write: function (c) {
				return typeof tr.transform === "function" ?
					tr.transform(c, ctl) : rc.enqueue(c);
			},
			close: function () {
				return P.resolve(typeof tr.flush === "function" ?
					tr.flush(ctl) : undefined).then(function () { rc.close(); });
			},
			abort: function (e) { rc.error(e); }
		});
	}

	def("ReadableStream", ReadableStream);
	def("WritableStream", WritableStream);
	def("TransformStream", TransformStream);
	def("ReadableStreamDefaultReader", function ReadableStreamDefaultReader(s) {
		return s.getReader();
	});
	def("ByteLengthQueuingStrategy", function (o) { this.highWaterMark = o && o.highWaterMark; this.size = function (c) { return c.byteLength; }; });
	def("CountQueuingStrategy", function (o) { this.highWaterMark = o && o.highWaterMark; this.size = function () { return 1; }; });
	function TextEncoderStream() {
		var e = new TextEncoder();
		TransformStream.call(this, { transform: function (c, ctl) { ctl.enqueue(e.encode(String(c))); } });
		this.encoding = "utf-8";
	}
	function TextDecoderStream(label, opt) {
		var d = new TextDecoder(label, opt);
		TransformStream.call(this, {
			transform: function (c, ctl) {
				var s = d.decode(c, { stream: true });
				if (s) ctl.enqueue(s);
			},
			flush: function (ctl) {
				var s = d.decode();
				if (s) ctl.enqueue(s);
			}
		});
		this.encoding = d.encoding;
	}
	def("TextEncoderStream", TextEncoderStream);
	def("TextDecoderStream", TextDecoderStream);

	/* fetch() bodies as one-chunk streams of UTF-8 bytes. */
	Object.defineProperty(Response.prototype, "body", { configurable: true,
		get: function () {
			if (this._stream !== undefined) return this._stream;
			var b = this._b;
			if (this._null) return (this._stream = null);
			this._stream = new ReadableStream({ start: function (c) {
				if (b) c.enqueue(utf8(b));
				c.close();
			} });
			return this._stream;
		},
		set: function (v) { if (v === null) this._null = true; } });
})();

/* Parsed <template> children are inert in a browser: move them into each
 * template's content fragment before the page's scripts walk the tree
 * (Alpine would otherwise initialise them in place, in the wrong scope). */
(function () {
	var tl = doc.getElementsByTagName("template"), a = [], i;

	for (i = 0; i < tl.length; i++)
		a.push(tl[i]);
	for (i = 0; i < a.length; i++)
		void a[i].content;
})();

})(globalThis);
