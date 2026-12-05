#include "web.h"
#include <string.h>
#include "page.h" // k_page[]: HTTP header + dashboard, generated from web/index.html

#define HDR_TAIL "Cache-Control: no-store\r\nConnection: close\r\n\r\n"
static const char k_400[] = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nContent-Length: 12\r\n" HDR_TAIL "bad request\n";
static const char k_403[] = "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nContent-Length: 10\r\n" HDR_TAIL "forbidden\n";
static const char k_404[] = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: 10\r\n" HDR_TAIL "not found\n";
static const char k_405[] = "HTTP/1.1 405 Method Not Allowed\r\nContent-Type: text/plain\r\nContent-Length: 19\r\n" HDR_TAIL "method not allowed\n";

#define STATUS_HDR_A "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
#define STATUS_HDR_LEN (sizeof(STATUS_HDR_A) - 1 + 3 + 2 + sizeof(HDR_TAIL) - 1)
#define STATUS_BODY_LEN (WEB_STATUS_LEN - STATUS_HDR_LEN)

// ---- request parsing ----

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// Value of header `name` ("\nhost:" form, lower case) in the request, or NULL. *vlen gets its length.
static const char *header(const char *r, uint16_t len, const char *name, uint16_t *vlen)
{
	uint16_t nl = (uint16_t)strlen(name);
	for (uint16_t i = 0; i + nl <= len; i++) {
		uint16_t k = 0;
		while (k < nl && lower(r[i + k]) == name[k]) k++;
		if (k < nl) continue;
		uint16_t s = (uint16_t)(i + nl);
		while (s < len && (r[s] == ' ' || r[s] == '\t')) s++;
		uint16_t e = s;
		while (e < len && r[e] != '\r' && r[e] != '\n') e++;
		*vlen = (uint16_t)(e - s);
		return r + s;
	}
	return 0;
}

static bool ends_with_ci(const char *s, uint16_t len, const char *suffix)
{
	uint16_t sl = (uint16_t)strlen(suffix);
	if (len < sl) return false;
	for (uint16_t i = 0; i < sl; i++)
		if (lower(s[len - sl + i]) != suffix[i]) return false;
	return true;
}

// Only answer requests addressed to the hub by its own name or address. This stops another
// site from reaching the panel by pointing a name of its own at 192.168.7.1 (DNS rebinding).
static bool host_ok(const char *r, uint16_t len)
{
	uint16_t n;
	const char *h = header(r, len, "\nhost:", &n);
	if (!h) return false;
	for (uint16_t i = 0; i < n; i++)
		if (h[i] == ':') { n = i; break; } // drop the port
	while (n && h[n - 1] == '.') n--;
	if (n == 11 && !memcmp(h, "192.168.7.1", 11)) return true;
	if (n == sizeof(NET_DNS_TLD) - 1 && ends_with_ci(h, n, NET_DNS_TLD)) return true;
	return ends_with_ci(h, n, "." NET_DNS_TLD);
}

// Decimal value of key in "a=1&b=2". -1 if missing or not a number.
static int32_t query_int(const char *q, uint16_t qlen, const char *key)
{
	uint16_t kl = (uint16_t)strlen(key);
	uint16_t i = 0;
	while (i < qlen) {
		uint16_t e = i;
		while (e < qlen && q[e] != '&') e++;
		if (e - i > kl && !memcmp(q + i, key, kl) && q[i + kl] == '=') {
			int32_t v = 0;
			uint16_t d = (uint16_t)(i + kl + 1);
			if (d == e || e - d > 6) return -1;
			for (; d < e; d++) {
				if (q[d] < '0' || q[d] > '9') return -1;
				v = v * 10 + (q[d] - '0');
			}
			return v;
		}
		i = (uint16_t)(e + 1);
	}
	return -1;
}

static bool is_path(const char *p, uint16_t plen, const char *want)
{
	return plen == strlen(want) && !memcmp(p, want, plen);
}

uint8_t web_request(web_t *w, const uint8_t *req, uint16_t len)
{
	const char *r = (const char *)req;
	bool post;
	uint16_t i;
	if (len >= 4 && !memcmp(r, "GET ", 4)) { post = false; i = 4; }
	else if (len >= 5 && !memcmp(r, "POST ", 5)) { post = true; i = 5; }
	else {
		// Anything else that looks like a method gets 405 (so does a CORS preflight); junk gets 400.
		for (i = 0; i < len && i < 8; i++)
			if (r[i] == ' ') return i ? WEB_405 : WEB_400;
		return WEB_400;
	}
	const char *path = r + i;
	uint16_t p = i;
	while (p < len && r[p] != ' ' && r[p] != '?' && r[p] != '\r' && r[p] != '\n') p++;
	uint16_t plen = (uint16_t)(p - i);
	const char *q = r + p;
	uint16_t qlen = 0;
	if (p < len && r[p] == '?') {
		q = r + p + 1;
		uint16_t e = (uint16_t)(p + 1);
		while (e < len && r[e] != ' ' && r[e] != '\r' && r[e] != '\n') e++;
		qlen = (uint16_t)(e - p - 1);
		p = e;
	}
	if (p >= len || r[p] != ' ') return WEB_400; // request line must be complete
	if (!host_ok(r, len)) return WEB_403;

	if (!post) {
		if (is_path(path, plen, "/") || is_path(path, plen, "/index.html")) return WEB_PAGE;
		if (is_path(path, plen, "/api/status")) return WEB_STATUS;
		if (plen > 5 && !memcmp(path, "/api/", 5)) return WEB_405;
		return WEB_404;
	}

	// State-changing requests need a header a plain cross-site form or fetch cannot add without
	// a CORS preflight, which is refused above.
	uint16_t n;
	if (!header(r, len, "\nx-hub:", &n)) return WEB_403;

	app_t *a = w->app;
	if (is_path(path, plen, "/api/port")) {
		int32_t port = query_int(q, qlen, "port"), on = query_int(q, qlen, "on");
		if (port < 1 || port > HUB_NUM_PORTS || on < 0 || on > 1) return WEB_400;
		uint8_t bit = (uint8_t)(1u << (port - 1));
		if (on) a->cfg.user_mask |= bit; else a->cfg.user_mask &= (uint8_t)~bit;
		return WEB_STATUS;
	}
	if (is_path(path, plen, "/api/config")) {
		int32_t f = query_int(q, qlen, "follow_pwren"), o = query_int(q, qlen, "oc_report");
		if (f > 1 || o > 1 || (f < 0 && o < 0)) return WEB_400;
		if (f >= 0) a->cfg.follow_pwren = f;
		if (o >= 0) a->cfg.oc_report = o;
		return WEB_STATUS;
	}
	if (is_path(path, plen, "/api/clear")) {
		app_clear_faults(a, w->now_ms);
		return WEB_STATUS;
	}
	if (is_path(path, plen, "/api/bootloader")) {
		if (!w->bootloader_req) {
			w->bootloader_req = true;
			w->bootloader_req_ms = w->now_ms;
		}
		return WEB_STATUS;
	}
	return WEB_404;
}

// ---- responses ----

typedef struct { char *p, *end; } out_t;

static void put(out_t *o, const char *s) { while (*s && o->p < o->end) *o->p++ = *s++; }

static void put_u(out_t *o, uint32_t v)
{
	char t[10];
	int n = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n && o->p < o->end) *o->p++ = t[--n];
}

static void put_kv(out_t *o, const char *key, uint32_t v) { put(o, key); put_u(o, v); }

static uint32_t input_ma(uint8_t cc)
{
	return cc == CC_3A0 ? INPUT_3A0_MA : cc == CC_1A5 ? INPUT_1A5_MA : INPUT_DEFAULT_MA;
}

static void status(const web_t *w, char *buf)
{
	const app_t *a = w->app;
	out_t o = { buf, buf + WEB_STATUS_LEN };
	put(&o, STATUS_HDR_A);
	put_u(&o, STATUS_BODY_LEN);
	put(&o, "\r\n" HDR_TAIL);
	put(&o, "{\"fw\":\"" HUB_FW_VERSION "\"");
	put_kv(&o, ",\"up\":", w->now_ms);
	put_kv(&o, ",\"cc\":", a->cc_valid ? a->cc_stable : 0);
	put_kv(&o, ",\"cc1\":", w->cc1);
	put_kv(&o, ",\"cc2\":", w->cc2);
	put_kv(&o, ",\"ma\":", a->cc_valid ? input_ma(a->cc_stable) : 0);
	put_kv(&o, ",\"budget\":", a->budget_ports);
	put_kv(&o, ",\"hub_pwr\":", w->hub_pwr_req);
	put_kv(&o, ",\"hub_oc\":", w->hub_oc);
	put_kv(&o, ",\"follow_pwren\":", a->cfg.follow_pwren);
	put_kv(&o, ",\"oc_report\":", a->cfg.oc_report);
	put_kv(&o, ",\"boot\":", w->bootloader_req);
	put(&o, ",\"ports\":[");
	for (int i = 0; i < HUB_NUM_PORTS; i++) {
		const port_t *p = &a->port[i];
		uint32_t left = 0;
		if (p->state == PORT_BACKOFF) {
			int32_t d = (int32_t)(p->since_ms + p->backoff_ms - w->now_ms);
			left = d > 0 ? (uint32_t)d : 0;
		}
		put(&o, i ? ",{" : "{");
		put_kv(&o, "\"en\":", (a->cfg.user_mask >> i) & 1);
		put_kv(&o, ",\"on\":", (w->permit_mask >> i) & 1);
		put_kv(&o, ",\"st\":", p->state);
		put_kv(&o, ",\"flt\":", (w->fault_raw >> i) & 1);
		put_kv(&o, ",\"fc\":", p->faults_total);
		put_kv(&o, ",\"bo\":", left);
		put(&o, "}");
	}
	put(&o, "]}");
	while (o.p < o.end) *o.p++ = ' ';
}

static const char *fixed(uint8_t res, uint32_t *len)
{
	switch (res) {
	case WEB_PAGE: *len = sizeof(k_page); return (const char *)k_page;
	case WEB_400: *len = sizeof(k_400) - 1; return k_400;
	case WEB_403: *len = sizeof(k_403) - 1; return k_403;
	case WEB_404: *len = sizeof(k_404) - 1; return k_404;
	case WEB_405: *len = sizeof(k_405) - 1; return k_405;
	default: *len = 0; return 0;
	}
}

uint32_t web_length(uint8_t res)
{
	if (res == WEB_STATUS) return WEB_STATUS_LEN;
	uint32_t len;
	fixed(res, &len);
	return len;
}

void web_read(const web_t *w, uint8_t res, uint32_t off, uint8_t *dst, uint16_t len)
{
	if (res == WEB_STATUS) {
		char buf[WEB_STATUS_LEN];
		status(w, buf);
		if (off > WEB_STATUS_LEN) off = WEB_STATUS_LEN;
		if (len > WEB_STATUS_LEN - off) len = (uint16_t)(WEB_STATUS_LEN - off);
		memcpy(dst, buf + off, len);
		return;
	}
	uint32_t total;
	const char *src = fixed(res, &total);
	if (!src || off >= total) return;
	if (len > total - off) len = (uint16_t)(total - off);
	memcpy(dst, src + off, len);
}
