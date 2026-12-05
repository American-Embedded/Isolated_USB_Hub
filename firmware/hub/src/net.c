#include "net.h"
#include <string.h>
#include "config.h"

#define ETH_HDR 14
#define IP_HDR 20
#define UDP_HDR 8
#define TCP_HDR 20
#define ETH_ARP 0x0806
#define ETH_IP 0x0800
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

static const uint8_t k_bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static inline int32_t seq_diff(uint32_t a, uint32_t b) { return (int32_t)(a - b); }
static inline int32_t elapsed(uint32_t now, uint32_t then) { return (int32_t)(now - then); }

// Ones-complement sum of big-endian 16-bit words, not folded.
static uint32_t sum(const uint8_t *p, uint32_t len, uint32_t acc)
{
	while (len > 1) {
		acc += (uint32_t)((p[0] << 8) | p[1]);
		p += 2;
		len -= 2;
	}
	if (len) acc += (uint32_t)(p[0] << 8);
	return acc;
}

static uint16_t fold(uint32_t acc)
{
	while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
	return (uint16_t)~acc;
}

// Checksum of a TCP or UDP segment with its IPv4 pseudo-header.
static uint16_t l4_sum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *seg, uint16_t len)
{
	uint32_t acc = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + proto + len;
	return fold(sum(seg, len, acc));
}

void net_init(net_t *n, const uint8_t mac[6], web_t *web)
{
	memset(n, 0, sizeof *n);
	memcpy(n->mac, mac, 6);
	n->web = web;
	n->iss_seed = 0x9E3779B9u ^ rd32(mac + 2);
}

// Ethernet + IPv4 header for a reply with l4_len bytes after the IP header. Returns the frame length.
static uint16_t ip_finish(net_t *n, uint8_t *out, const uint8_t *dmac, uint32_t src, uint32_t dst, uint8_t proto, uint16_t l4_len)
{
	memcpy(out, dmac, 6);
	memcpy(out + 6, n->mac, 6);
	wr16(out + 12, ETH_IP);
	uint8_t *ip = out + ETH_HDR;
	ip[0] = 0x45;
	ip[1] = 0;
	wr16(ip + 2, (uint16_t)(IP_HDR + l4_len));
	wr16(ip + 4, n->ip_id++);
	wr16(ip + 6, 0x4000); // don't fragment
	ip[8] = 64;
	ip[9] = proto;
	wr16(ip + 10, 0);
	wr32(ip + 12, src);
	wr32(ip + 16, dst);
	wr16(ip + 10, fold(sum(ip, IP_HDR, 0)));
	n->tx_frames++;
	return (uint16_t)(ETH_HDR + IP_HDR + l4_len);
}

// ---- ARP ----

static uint16_t arp_in(net_t *n, const uint8_t *f, uint16_t len, uint8_t *out)
{
	const uint8_t *a = f + ETH_HDR;
	if (len < ETH_HDR + 28) return 0;
	if (rd16(a) != 1 || rd16(a + 2) != ETH_IP || a[4] != 6 || a[5] != 4 || rd16(a + 6) != 1) return 0;
	if (rd32(a + 24) != NET_IP) return 0;
	memcpy(out, a + 8, 6);
	memcpy(out + 6, n->mac, 6);
	wr16(out + 12, ETH_ARP);
	uint8_t *r = out + ETH_HDR;
	wr16(r, 1);
	wr16(r + 2, ETH_IP);
	r[4] = 6;
	r[5] = 4;
	wr16(r + 6, 2);
	memcpy(r + 8, n->mac, 6);
	wr32(r + 14, NET_IP);
	memcpy(r + 18, a + 8, 10); // sender MAC + IP become the target
	memset(r + 28, 0, 18);     // pad to the 60-byte minimum
	n->tx_frames++;
	return 60;
}

// ---- ICMP echo ----

static uint16_t icmp_in(net_t *n, const uint8_t *f, const uint8_t *p, uint16_t plen, uint32_t src, uint8_t *out)
{
	if (plen < 8 || p[0] != 8 || p[1] != 0) return 0;
	if (fold(sum(p, plen, 0)) != 0) return 0;
	uint8_t *r = out + ETH_HDR + IP_HDR;
	memcpy(r, p, plen);
	r[0] = 0;
	wr16(r + 2, 0);
	wr16(r + 2, fold(sum(r, plen, 0)));
	return ip_finish(n, out, f + 6, NET_IP, src, 1, plen);
}

// ---- UDP: DHCP server and DNS responder ----

static uint16_t udp_finish(net_t *n, uint8_t *out, const uint8_t *dmac, uint32_t dst, uint16_t sport, uint16_t dport, uint16_t dlen)
{
	uint8_t *u = out + ETH_HDR + IP_HDR;
	uint16_t ulen = (uint16_t)(UDP_HDR + dlen);
	wr16(u, sport);
	wr16(u + 2, dport);
	wr16(u + 4, ulen);
	wr16(u + 6, 0);
	uint16_t c = l4_sum(NET_IP, dst, 17, u, ulen);
	wr16(u + 6, c ? c : 0xffff);
	return ip_finish(n, out, dmac, NET_IP, dst, 17, ulen);
}

#define DHCP_FIXED 240 // BOOTP header + magic cookie
#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_ACK 5
#define DHCP_NAK 6
#define DHCP_INFORM 8

static uint8_t *opt(uint8_t *o, uint8_t code, uint8_t len, const void *data)
{
	*o++ = code;
	*o++ = len;
	memcpy(o, data, len);
	return o + len;
}

static uint8_t *opt32(uint8_t *o, uint8_t code, uint32_t v)
{
	uint8_t b[4];
	wr32(b, v);
	return opt(o, code, 4, b);
}

static uint16_t dhcp_in(net_t *n, const uint8_t *d, uint16_t dlen, uint8_t *out)
{
	if (dlen < DHCP_FIXED || d[0] != 1 || d[1] != 1 || d[2] != 6) return 0;
	if (rd32(d + 236) != 0x63825363u) return 0;
	uint8_t type = 0;
	uint32_t want = 0, server = 0;
	bool has_want = false, has_server = false;
	uint16_t i = DHCP_FIXED;
	while (i < dlen) {
		uint8_t code = d[i++];
		if (code == 0) continue;
		if (code == 255 || i >= dlen) break;
		uint8_t l = d[i++];
		if (i + l > dlen) break;
		if (code == 53 && l == 1) type = d[i];
		if (code == 50 && l == 4) { want = rd32(d + i); has_want = true; }
		if (code == 54 && l == 4) { server = rd32(d + i); has_server = true; }
		i = (uint16_t)(i + l);
	}
	uint32_t ciaddr = rd32(d + 12);
	uint8_t reply;
	uint32_t yiaddr = NET_HOST_IP;
	if (type == DHCP_DISCOVER) {
		reply = DHCP_OFFER;
	} else if (type == DHCP_REQUEST) {
		if (has_server && server != NET_IP) return 0; // the client took another server's offer
		uint32_t addr = has_want ? want : ciaddr;
		reply = addr == NET_HOST_IP ? DHCP_ACK : DHCP_NAK;
	} else if (type == DHCP_INFORM) {
		reply = DHCP_ACK;
		yiaddr = 0;
	} else {
		return 0;
	}

	uint8_t *r = out + ETH_HDR + IP_HDR + UDP_HDR;
	memset(r, 0, DHCP_FIXED);
	r[0] = 2;
	r[1] = 1;
	r[2] = 6;
	memcpy(r + 4, d + 4, 4);   // xid
	memcpy(r + 10, d + 10, 2); // flags
	if (reply == DHCP_ACK) memcpy(r + 12, d + 12, 4); // ciaddr
	if (reply != DHCP_NAK) {
		wr32(r + 16, yiaddr);
		wr32(r + 20, NET_IP);
	}
	memcpy(r + 28, d + 28, 16); // chaddr
	wr32(r + 236, 0x63825363u);
	uint8_t *o = r + DHCP_FIXED;
	o = opt(o, 53, 1, &reply);
	o = opt32(o, 54, NET_IP);
	if (reply != DHCP_NAK) {
		if (type != DHCP_INFORM) o = opt32(o, 51, NET_LEASE_S);
		o = opt32(o, 1, NET_MASK);
		o = opt32(o, 6, NET_IP); // DNS server: this device
#if NET_DHCP_DOMAIN
		o = opt(o, 15, sizeof(NET_DNS_TLD) - 1, NET_DNS_TLD);
#endif
		// No option 3 (router): the host must keep its own default route.
	}
	*o++ = 255;
	uint16_t rlen = (uint16_t)(o - r);
	while (rlen < 300) r[rlen++] = 0; // BOOTP minimum
	// Broadcast: the client may not have an address yet.
	return udp_finish(n, out, k_bcast, 0xffffffffu, 67, 68, rlen);
}

static bool label_is(const uint8_t *l, uint8_t len, const char *want)
{
	if (len != strlen(want)) return false;
	for (uint8_t i = 0; i < len; i++) {
		uint8_t c = l[i];
		if (c >= 'A' && c <= 'Z') c = (uint8_t)(c + 32);
		if (c != (uint8_t)want[i]) return false;
	}
	return true;
}

static uint16_t dns_in(net_t *n, const uint8_t *f, const uint8_t *d, uint16_t dlen, uint32_t src, uint16_t sport, uint8_t *out)
{
	if (dlen < 12 + 5) return 0;
	uint16_t flags = rd16(d + 2);
	if (flags & 0x8000) return 0; // a response
	// Walk the first question.
	uint16_t i = 12;
	uint8_t labels = 0;
	const uint8_t *last = 0, *prev = 0;
	uint8_t last_len = 0, prev_len = 0;
	for (;;) {
		if (i >= dlen) return 0;
		uint8_t l = d[i];
		if (l == 0) { i++; break; }
		if (l > 63 || i + 1 + l > dlen) return 0; // compression is not valid in a question
		prev = last; prev_len = last_len;
		last = d + i + 1; last_len = l;
		labels++;
		i = (uint16_t)(i + 1 + l);
	}
	if (i + 4 > dlen) return 0;
	uint16_t qtype = rd16(d + i), qclass = rd16(d + i + 2);
	uint16_t qend = (uint16_t)(i + 4);

	bool ours = false;
	if (labels >= 1 && label_is(last, last_len, NET_DNS_TLD)) {
#if NET_DNS_WILDCARD
		ours = true;
		(void)prev; (void)prev_len;
#else
		ours = labels == 2 && label_is(prev, prev_len, NET_DNS_NAME);
#endif
	}
	uint8_t rcode = 0;
	bool answer = false;
	if ((flags & 0x7800) != 0 || rd16(d + 4) != 1) rcode = 4;      // not a standard single query
	else if (!ours) rcode = 5;                                     // REFUSED: ask another server
	else if (qclass == 1 && (qtype == 1 || qtype == 255)) answer = true;
	// Other record types of our names (AAAA, HTTPS ...): no error, no data.

	uint8_t *r = out + ETH_HDR + IP_HDR + UDP_HDR;
	memcpy(r, d, qend);
	wr16(r + 2, (uint16_t)(0x8400 | (flags & 0x7900) | rcode)); // QR, AA, opcode and RD copied
	wr16(r + 4, 1);
	wr16(r + 6, answer ? 1 : 0);
	wr16(r + 8, 0);
	wr16(r + 10, 0);
	uint16_t rlen = qend;
	if (answer) {
		uint8_t *a = r + rlen;
		wr16(a, 0xC00C); // the name in the question
		wr16(a + 2, 1);
		wr16(a + 4, 1);
		wr32(a + 6, 60);
		wr16(a + 10, 4);
		wr32(a + 12, NET_IP);
		rlen = (uint16_t)(rlen + 16);
	}
	return udp_finish(n, out, f + 6, src, 53, sport, rlen);
}

static uint16_t udp_in(net_t *n, const uint8_t *f, const uint8_t *p, uint16_t plen, uint32_t src, uint32_t dst, uint8_t *out)
{
	if (plen < UDP_HDR) return 0;
	uint16_t ulen = rd16(p + 4);
	if (ulen < UDP_HDR || ulen > plen) return 0;
	if (rd16(p + 6) != 0 && l4_sum(src, dst, 17, p, ulen) != 0) return 0;
	uint16_t sport = rd16(p), dport = rd16(p + 2);
	const uint8_t *d = p + UDP_HDR;
	uint16_t dlen = (uint16_t)(ulen - UDP_HDR);
	if (dport == 67) return dhcp_in(n, d, dlen, out);
	if (dport == 53 && dst == NET_IP && dlen <= 512) return dns_in(n, f, d, dlen, src, sport, out);
	return 0;
}

// ---- TCP ----

static void conn_free(tcp_conn_t *c) { c->state = TCP_FREE; }

// Sequence number just past our FIN.
static uint32_t snd_end(const tcp_conn_t *c) { return c->iss + 1 + c->resp_len + 1; }

static uint16_t tcp_finish(net_t *n, uint8_t *out, const uint8_t *dmac, uint32_t dst, uint16_t sport, uint16_t dport,
	uint32_t seq, uint32_t ack, uint8_t flags, bool mss_opt, uint16_t dlen)
{
	uint8_t *t = out + ETH_HDR + IP_HDR;
	uint8_t hl = (uint8_t)(TCP_HDR + (mss_opt ? 4 : 0));
	wr16(t, sport);
	wr16(t + 2, dport);
	wr32(t + 4, seq);
	wr32(t + 8, ack);
	t[12] = (uint8_t)((hl / 4) << 4);
	t[13] = flags;
	wr16(t + 14, (flags & TCP_RST) ? 0 : NET_TCP_WINDOW);
	wr16(t + 16, 0);
	wr16(t + 18, 0);
	if (mss_opt) {
		t[20] = 2;
		t[21] = 4;
		wr16(t + 22, NET_TCP_MSS);
	}
	uint16_t tlen = (uint16_t)(hl + dlen);
	wr16(t + 16, l4_sum(NET_IP, dst, 6, t, tlen));
	return ip_finish(n, out, dmac, NET_IP, dst, 6, tlen);
}

static uint16_t tcp_ctl(net_t *n, tcp_conn_t *c, uint8_t *out, uint8_t flags, uint32_t seq)
{
	bool syn = flags & TCP_SYN;
	return tcp_finish(n, out, c->mac, c->rip, 80, c->rport, seq, c->rcv_nxt, flags, syn, 0);
}

static uint16_t tcp_synack(net_t *n, tcp_conn_t *c, uint8_t *out, uint32_t now)
{
	c->t_rtx = now;
	return tcp_ctl(n, c, out, TCP_SYN | TCP_ACK, c->iss);
}

static uint16_t tcp_reset_conn(net_t *n, tcp_conn_t *c, uint8_t *out)
{
	uint16_t len = tcp_ctl(n, c, out, TCP_RST | TCP_ACK, c->snd_nxt);
	n->tcp_rst_sent++;
	conn_free(c);
	return len;
}

// Next response segment (data and/or FIN), if the send-ahead and the peer's window allow one.
static uint16_t tcp_send_next(net_t *n, tcp_conn_t *c, uint8_t *out, uint32_t now)
{
	if (c->state != TCP_SEND) return 0;
	uint32_t off = c->snd_nxt - (c->iss + 1);
	if (off > c->resp_len) return 0; // FIN already sent
	uint32_t inflight = c->snd_nxt - c->snd_una;
	if (inflight >= (uint32_t)NET_TCP_AHEAD * c->mss) return 0;
	uint32_t len = c->resp_len - off;
	if (len > c->mss) len = c->mss;
	uint32_t room = c->snd_wnd > inflight ? c->snd_wnd - inflight : 0;
	if (len > room) len = room;
	if (len == 0 && off < c->resp_len) return 0; // window closed
	bool fin = off + len == c->resp_len;
	if (len) web_read(n->web, c->res, off, out + ETH_HDR + IP_HDR + TCP_HDR, (uint16_t)len);
	uint8_t flags = (uint8_t)(TCP_ACK | (len ? TCP_PSH : 0) | (fin ? TCP_FIN : 0));
	uint32_t seq = c->snd_nxt;
	if (inflight == 0) c->t_rtx = now;
	c->snd_nxt += len + (fin ? 1 : 0);
	if (seq_diff(c->snd_nxt, c->snd_max) > 0) c->snd_max = c->snd_nxt;
	return tcp_finish(n, out, c->mac, c->rip, 80, c->rport, seq, c->rcv_nxt, flags, false, (uint16_t)len);
}

static void tcp_respond(net_t *n, tcp_conn_t *c, uint8_t res)
{
	c->res = res;
	c->resp_len = web_length(res);
	c->state = TCP_SEND;
	(void)n;
}

static tcp_conn_t *conn_find(net_t *n, uint32_t rip, uint16_t rport)
{
	for (int i = 0; i < NET_TCP_CONNS; i++) {
		tcp_conn_t *c = &n->conn[i];
		if (c->state != TCP_FREE && c->rip == rip && c->rport == rport) return c;
	}
	return 0;
}

static tcp_conn_t *conn_alloc(net_t *n)
{
	tcp_conn_t *victim = 0;
	for (int i = 0; i < NET_TCP_CONNS; i++) {
		tcp_conn_t *c = &n->conn[i];
		if (c->state == TCP_FREE) return c;
		// Closed connections that only linger, then ones that only wait for the peer's FIN, can be given up.
		if (c->state < TCP_CLOSING) continue;
		if (!victim || c->state > victim->state || (c->state == victim->state && seq_diff(victim->t_progress, c->t_progress) > 0)) victim = c;
	}
	return victim;
}

static void conn_open(net_t *n, tcp_conn_t *c, const uint8_t *f, uint32_t rip, uint16_t rport, uint32_t seq, uint16_t wnd,
	const uint8_t *opts, uint8_t optlen, uint32_t now)
{
	memset(c, 0, sizeof *c);
	c->state = TCP_SYN_RCVD;
	memcpy(c->mac, f + 6, 6);
	c->rip = rip;
	c->rport = rport;
	c->mss = NET_TCP_MSS_MIN;
	for (uint8_t i = 0; i < optlen;) {
		uint8_t k = opts[i];
		if (k == 0) break;
		if (k == 1) { i++; continue; }
		if (i + 1 >= optlen || opts[i + 1] < 2 || i + opts[i + 1] > optlen) break;
		if (k == 2 && opts[i + 1] == 4) {
			uint16_t m = rd16(opts + i + 2);
			c->mss = m > NET_TCP_MSS ? NET_TCP_MSS : m < NET_TCP_MSS_MIN ? NET_TCP_MSS_MIN : m;
		}
		i = (uint8_t)(i + opts[i + 1]);
	}
	n->iss_seed = n->iss_seed * 1664525u + 1013904223u + now;
	c->iss = n->iss_seed;
	c->snd_una = c->iss;
	c->snd_nxt = c->snd_max = c->iss + 1;
	c->rcv_nxt = seq + 1;
	c->snd_wnd = wnd;
	c->t_progress = now;
}

static uint16_t tcp_in(net_t *n, const uint8_t *f, const uint8_t *p, uint16_t plen, uint32_t src, uint8_t *out, uint32_t now)
{
	if (plen < TCP_HDR) return 0;
	uint8_t hl = (uint8_t)((p[12] >> 4) * 4);
	if (hl < TCP_HDR || hl > plen) return 0;
	if (l4_sum(src, NET_IP, 6, p, plen) != 0) return 0;
	uint16_t sport = rd16(p), dport = rd16(p + 2);
	uint32_t seq = rd32(p + 4), ack = rd32(p + 8);
	uint8_t flags = p[13];
	uint16_t wnd = rd16(p + 14);
	const uint8_t *data = p + hl;
	uint16_t dlen = (uint16_t)(plen - hl);

	tcp_conn_t *c = dport == 80 ? conn_find(n, src, sport) : 0;

	if (c && (flags & TCP_SYN) && !(flags & TCP_RST)) {
		if (c->state == TCP_SYN_RCVD && seq + 1 == c->rcv_nxt) return tcp_synack(n, c, out, now); // SYN sent again
		conn_free(c); // the peer reused the port for a new connection
		c = 0;
	}

	if (!c) {
		if (flags & TCP_RST) return 0;
		if (dport == 80 && (flags & (TCP_SYN | TCP_ACK | TCP_FIN)) == TCP_SYN) {
			c = conn_alloc(n);
			if (!c) return 0; // table full: the peer sends its SYN again
			conn_open(n, c, f, src, sport, seq, wnd, p + TCP_HDR, (uint8_t)(hl - TCP_HDR), now);
			return tcp_synack(n, c, out, now);
		}
		// Closed port (HTTPS probes on 443 land here) or a segment for a connection that is gone:
		// reset at once, so the peer does not wait for a timeout.
		n->tcp_rst_sent++;
		if (flags & TCP_ACK) return tcp_finish(n, out, f + 6, src, dport, sport, ack, 0, TCP_RST, false, 0);
		uint32_t end = seq + dlen + ((flags & TCP_SYN) ? 1 : 0) + ((flags & TCP_FIN) ? 1 : 0);
		return tcp_finish(n, out, f + 6, src, dport, sport, 0, end, TCP_RST | TCP_ACK, false, 0);
	}

	if (flags & TCP_RST) {
		if (seq == c->rcv_nxt) conn_free(c);
		return 0;
	}
	if (!(flags & TCP_ACK)) return 0;
	if (c->state == TCP_DONE) {
		// Both sides closed. Our last ACK may have been lost: acknowledge a repeated FIN again.
		return (dlen || (flags & TCP_FIN)) ? tcp_ctl(n, c, out, TCP_ACK, c->snd_nxt) : 0;
	}

	if (c->state == TCP_SYN_RCVD) {
		if (ack != c->iss + 1) return 0;
		c->state = TCP_OPEN;
		c->snd_una = ack;
		c->retries = 0;
	} else if (seq_diff(ack, c->snd_una) > 0 && seq_diff(ack, c->snd_max) <= 0) {
		c->snd_una = ack;
		if (seq_diff(c->snd_nxt, ack) < 0) c->snd_nxt = ack;
		c->retries = 0;
		c->t_rtx = now;
	}
	c->snd_wnd = wnd;
	c->t_progress = now;

	bool need_ack = false;
	if (dlen || (flags & TCP_FIN)) {
		need_ack = true;
		if (seq == c->rcv_nxt) {
			if (dlen) {
				c->rcv_nxt += dlen;
				// The first data segment is the request. Anything after it is acknowledged and dropped.
				if (c->state == TCP_OPEN) tcp_respond(n, c, web_request(n->web, data, dlen));
			}
			if (flags & TCP_FIN) {
				c->rcv_nxt++;
				c->peer_fin = true;
				if (c->state == TCP_OPEN) tcp_respond(n, c, WEB_NONE); // closed without a request
			}
		}
		// Out of order or repeated: just acknowledge what we have.
	}

	if (c->state == TCP_SEND && c->snd_una == snd_end(c)) c->state = TCP_CLOSING; // response and FIN acknowledged
	if (c->state == TCP_CLOSING && c->peer_fin) {
		c->state = TCP_DONE;
		return need_ack ? tcp_ctl(n, c, out, TCP_ACK, c->snd_nxt) : 0;
	}
	uint16_t len = tcp_send_next(n, c, out, now);
	if (len) return len;
	return need_ack ? tcp_ctl(n, c, out, TCP_ACK, c->snd_nxt) : 0;
}

static uint32_t rto(const tcp_conn_t *c)
{
	uint32_t t = (uint32_t)NET_TCP_RTO_MS << c->retries;
	return t > NET_TCP_RTO_MAX_MS ? NET_TCP_RTO_MAX_MS : t;
}

uint16_t net_poll(net_t *n, uint8_t *out, uint32_t now)
{
	for (int k = 0; k < NET_TCP_CONNS; k++) {
		n->rr = (uint8_t)((n->rr + 1) % NET_TCP_CONNS);
		tcp_conn_t *c = &n->conn[n->rr];
		if (c->state == TCP_FREE) continue;
		if (c->state == TCP_DONE) {
			if (elapsed(now, c->t_progress) >= NET_TCP_LINGER_MS) conn_free(c);
			continue;
		}
		if (elapsed(now, c->t_progress) >= NET_TCP_IDLE_MS) {
			if (c->state == TCP_CLOSING) { conn_free(c); continue; } // our side is done: just forget it
			return tcp_reset_conn(n, c, out);
		}
		if (c->snd_una != c->snd_max && elapsed(now, c->t_rtx) >= (int32_t)rto(c)) {
			// Nothing acknowledged for a while: go back and send again from the last acknowledged byte.
			if (++c->retries > NET_TCP_RETRIES) return tcp_reset_conn(n, c, out);
			n->tcp_rtx++;
			if (c->state == TCP_SYN_RCVD) return tcp_synack(n, c, out, now);
			c->snd_nxt = c->snd_una;
			c->t_rtx = now;
		}
		uint16_t len = tcp_send_next(n, c, out, now);
		if (len) return len;
	}
	return 0;
}

// ---- IPv4 and Ethernet ----

static uint16_t ip_in(net_t *n, const uint8_t *f, uint16_t len, uint8_t *out, uint32_t now)
{
	const uint8_t *ip = f + ETH_HDR;
	if (len < ETH_HDR + IP_HDR || (ip[0] >> 4) != 4) return 0;
	uint16_t ihl = (uint16_t)((ip[0] & 15) * 4);
	uint16_t total = rd16(ip + 2);
	if (ihl < IP_HDR || total < ihl || total > len - ETH_HDR) return 0;
	if (fold(sum(ip, ihl, 0)) != 0) return 0;
	if (rd16(ip + 6) & 0x3fff) return 0; // fragments are not reassembled
	uint32_t src = rd32(ip + 12), dst = rd32(ip + 16);
	const uint8_t *p = ip + ihl;
	uint16_t plen = (uint16_t)(total - ihl);
	bool to_us = dst == NET_IP;
	bool bcast = dst == 0xffffffffu || dst == (NET_IP | ~NET_MASK);
	if (ip[9] == 17 && (to_us || bcast)) return udp_in(n, f, p, plen, src, dst, out);
	if (!to_us || (f[0] & 1)) return 0;
	if (ip[9] == 1) return icmp_in(n, f, p, plen, src, out);
	if (ip[9] == 6) return tcp_in(n, f, p, plen, src, out, now);
	return 0;
}

uint16_t net_input(net_t *n, const uint8_t *f, uint16_t len, uint8_t *out, uint32_t now)
{
	n->rx_frames++;
	uint16_t r = 0;
	if (len >= ETH_HDR && len <= NET_FRAME_MAX && ((f[0] & 1) || !memcmp(f, n->mac, 6))) {
		uint16_t type = rd16(f + 12);
		if (type == ETH_ARP) r = arp_in(n, f, len, out);
		else if (type == ETH_IP) r = ip_in(n, f, len, out, now);
	}
	if (!r) n->rx_dropped++;
	return r;
}
