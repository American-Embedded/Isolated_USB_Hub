// Host unit tests for the control-panel network code: src/ncm.c, src/net.c, src/web.c.
// A small TCP client model talks to the stack frame by frame, with optional packet loss.
// Build and run: make test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "ncm.h"
#include "page.h"

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 40) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static const uint8_t DEV_MAC[6] = { 0x02, 0xfc, 0xc1, 0x11, 0x22, 0x33 };
static const uint8_t HOST_MAC[6] = { 0x02, 0xfc, 0xc0, 0x11, 0x22, 0x33 };
#define HOST_IP NET_HOST_IP

static app_t g_app;
static web_t g_web;
static net_t g_net;
static uint8_t g_out[NET_FRAME_MAX + 64];
#define GUARD 0xA5

static void setup(void)
{
	app_init(&g_app);
	memset(&g_web, 0, sizeof g_web);
	g_web.app = &g_app;
	net_init(&g_net, DEV_MAC, &g_web);
}

// Every call into the stack goes through these, so the output bound is always checked.
static uint16_t dev_in(const uint8_t *f, uint16_t len, uint32_t now)
{
	memset(g_out + NET_FRAME_MAX, GUARD, 64);
	uint16_t r = net_input(&g_net, f, len, g_out, now);
	CHECK(r <= NET_FRAME_MAX, "reply too long: %u", r);
	for (int i = 0; i < 64; i++) if (g_out[NET_FRAME_MAX + i] != GUARD) { CHECK(0, "wrote past the frame buffer"); break; }
	return r;
}

static uint16_t dev_poll(uint32_t now)
{
	memset(g_out + NET_FRAME_MAX, GUARD, 64);
	uint16_t r = net_poll(&g_net, g_out, now);
	CHECK(r <= NET_FRAME_MAX, "frame too long: %u", r);
	for (int i = 0; i < 64; i++) if (g_out[NET_FRAME_MAX + i] != GUARD) { CHECK(0, "wrote past the frame buffer"); break; }
	return r;
}

// ---- independent packet helpers (not shared with net.c) ----

static void p16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void p32(uint8_t *p, uint32_t v) { p16(p, v >> 16); p16(p + 2, v & 0xffff); }
static unsigned g16(const uint8_t *p) { return (unsigned)(p[0] << 8 | p[1]); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)g16(p) << 16 | g16(p + 2); }

static uint16_t csum(const uint8_t *p, size_t len, uint32_t acc)
{
	for (size_t i = 0; i < len; i++) acc += (i & 1) ? p[i] : (uint32_t)p[i] << 8;
	while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
	return (uint16_t)~acc;
}

static uint32_t pseudo(uint32_t src, uint32_t dst, uint8_t proto, uint16_t len)
{
	return (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + proto + len;
}

static uint16_t mk_ip(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint8_t proto, uint16_t l4len)
{
	memcpy(f, dmac, 6);
	memcpy(f + 6, HOST_MAC, 6);
	p16(f + 12, 0x0800);
	uint8_t *ip = f + 14;
	memset(ip, 0, 20);
	ip[0] = 0x45;
	p16(ip + 2, 20 + l4len);
	ip[8] = 64;
	ip[9] = proto;
	p32(ip + 12, src);
	p32(ip + 16, dst);
	p16(ip + 10, csum(ip, 20, 0));
	return (uint16_t)(34 + l4len);
}

static uint16_t mk_udp(uint8_t *f, const uint8_t *dmac, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t *d, uint16_t dlen)
{
	uint8_t *u = f + 34;
	p16(u, sport);
	p16(u + 2, dport);
	p16(u + 4, 8 + dlen);
	p16(u + 6, 0);
	memcpy(u + 8, d, dlen);
	p16(u + 6, csum(u, 8 + dlen, pseudo(src, dst, 17, 8 + dlen)));
	return mk_ip(f, dmac, src, dst, 17, 8 + dlen);
}

static uint16_t mk_tcp(uint8_t *f, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags, bool mss, const void *d, uint16_t dlen)
{
	uint8_t *t = f + 34;
	uint8_t hl = mss ? 24 : 20;
	memset(t, 0, hl);
	p16(t, sport);
	p16(t + 2, dport);
	p32(t + 4, seq);
	p32(t + 8, ack);
	t[12] = (uint8_t)((hl / 4) << 4);
	t[13] = flags;
	p16(t + 14, 65535);
	if (mss) { t[20] = 2; t[21] = 4; p16(t + 22, 1460); }
	if (dlen) memcpy(t + hl, d, dlen);
	p16(t + 16, csum(t, hl + dlen, pseudo(HOST_IP, NET_IP, 6, hl + dlen)));
	return mk_ip(f, DEV_MAC, HOST_IP, NET_IP, 6, hl + dlen);
}

// Check Ethernet/IP framing of a reply; returns the L4 payload and its length.
static const uint8_t *check_ip(const uint8_t *f, uint16_t len, uint8_t proto, uint16_t *l4len)
{
	CHECK(len >= 34, "short reply %u", len);
	CHECK(!memcmp(f + 6, DEV_MAC, 6), "source MAC");
	CHECK(g16(f + 12) == 0x0800, "ethertype");
	const uint8_t *ip = f + 14;
	CHECK(ip[0] == 0x45 && ip[9] == proto, "IP header");
	CHECK(csum(ip, 20, 0) == 0, "IP checksum");
	CHECK(g32(ip + 12) == NET_IP, "IP source");
	CHECK(g16(ip + 2) == (unsigned)(len - 14), "IP total length %u vs frame %u", g16(ip + 2), len);
	*l4len = (uint16_t)(g16(ip + 2) - 20);
	CHECK(csum(ip + 20, *l4len, pseudo(g32(ip + 12), g32(ip + 16), proto, *l4len)) == 0 || proto == 1, "L4 checksum");
	return ip + 20;
}

// ---- NCM ----

static void test_ncm(void)
{
	uint8_t ntb[NCM_NTB_MAX];
	for (uint16_t flen = 14; flen <= NCM_FRAME_MAX; flen++) {
		for (uint16_t i = 0; i < flen; i++) ntb[NCM_TX_HDR + i] = (uint8_t)(i * 7 + flen);
		uint16_t total = ncm_wrap(ntb, flen, flen);
		CHECK(total % 64 != 0 && total <= NCM_TX_BUF && total <= NCM_NTB_MAX, "len %u -> %u", flen, total);
		ncm_iter_t it;
		uint16_t off, dl;
		CHECK(ncm_begin(ntb, total, &it), "own block rejected, len %u", flen);
		CHECK(ncm_next(ntb, total, &it, &off, &dl) && off == NCM_TX_HDR && dl == flen, "datagram of %u", flen);
		CHECK(!ncm_next(ntb, total, &it, &off, &dl), "one datagram only");
	}
	// A block the way Linux builds it: NDP after the datagrams, three datagrams, chained NDP.
	memset(ntb, 0, sizeof ntb);
	memcpy(ntb, "NCMH", 4);
	ntb[4] = 12; ntb[8] = 0x00; ntb[9] = 0x02; // 512 bytes
	ntb[10] = 0x00; ntb[11] = 0x01;            // NDP at 256
	memcpy(ntb + 256, "NCM0", 4);
	ntb[260] = 16; ntb[262] = 0x20; ntb[263] = 0x01; // next NDP at 288
	ntb[264] = 12; ntb[266] = 60;                    // datagram 12..72
	memcpy(ntb + 288, "NCM0", 4);
	ntb[292] = 20;
	ntb[296] = 72; ntb[298] = 60;
	ntb[300] = 132; ntb[302] = 100;
	ncm_iter_t it;
	uint16_t off, dl;
	CHECK(ncm_begin(ntb, 512, &it), "linux-style block");
	CHECK(ncm_next(ntb, 512, &it, &off, &dl) && off == 12 && dl == 60, "datagram 1");
	CHECK(ncm_next(ntb, 512, &it, &off, &dl) && off == 72 && dl == 60, "datagram 2");
	CHECK(ncm_next(ntb, 512, &it, &off, &dl) && off == 132 && dl == 100, "datagram 3");
	CHECK(!ncm_next(ntb, 512, &it, &off, &dl), "end");
	// An NDP chain that loops must end.
	ntb[294] = 0x00; ntb[295] = 0x01; // 288 -> 256 -> 288 ...
	CHECK(ncm_begin(ntb, 512, &it), "looping block starts");
	int count = 0;
	while (ncm_next(ntb, 512, &it, &off, &dl) && count < 1000) count++;
	CHECK(count < 100, "NDP loop terminates (%d)", count);
	// Rejects.
	ntb[0] = 'X';
	CHECK(!ncm_begin(ntb, 512, &it), "bad signature");
	ntb[0] = 'N';
	CHECK(!ncm_begin(ntb, 300, &it), "block longer than the transfer");
	CHECK(!ncm_begin(ntb, 20, &it), "too short");
	// Random blocks never read out of bounds (ASan checks) and always terminate.
	srand(777);
	for (int k = 0; k < 200000; k++) {
		uint16_t len = (uint16_t)(rand() % 600);
		uint8_t *b = malloc(len ? len : 1);
		for (uint16_t i = 0; i < len; i++) b[i] = (uint8_t)rand();
		if (len >= 28 && rand() % 4) {
			memcpy(b, "NCMH", 4); b[4] = 12; b[5] = 0;
			b[8] = (uint8_t)len; b[9] = (uint8_t)(len >> 8);
			uint16_t ndp = (uint16_t)((rand() % len) & ~3);
			b[10] = (uint8_t)ndp; b[11] = (uint8_t)(ndp >> 8);
			if (ndp + 8 <= len) { memcpy(b + ndp, "NCM0", 4); b[ndp + 5] = 0; }
		}
		if (ncm_begin(b, len, &it)) {
			int n = 0;
			while (ncm_next(b, len, &it, &off, &dl)) {
				CHECK((uint32_t)off + dl <= len && dl >= 14, "datagram out of bounds");
				if (++n > 2000) { CHECK(0, "walk does not terminate"); break; }
			}
		}
		free(b);
	}
}

// ---- ARP / ICMP ----

static void test_arp_icmp(void)
{
	setup();
	uint8_t f[128];
	memset(f, 0, sizeof f);
	memset(f, 0xff, 6);
	memcpy(f + 6, HOST_MAC, 6);
	p16(f + 12, 0x0806);
	uint8_t *a = f + 14;
	p16(a, 1); p16(a + 2, 0x0800); a[4] = 6; a[5] = 4; p16(a + 6, 1);
	memcpy(a + 8, HOST_MAC, 6); p32(a + 14, HOST_IP); p32(a + 24, NET_IP);
	uint16_t r = dev_in(f, 42, 0);
	CHECK(r == 60, "ARP reply length %u", r);
	CHECK(!memcmp(g_out, HOST_MAC, 6) && !memcmp(g_out + 6, DEV_MAC, 6) && g16(g_out + 12) == 0x0806, "ARP reply addressing");
	CHECK(g16(g_out + 20) == 2 && !memcmp(g_out + 22, DEV_MAC, 6) && g32(g_out + 28) == NET_IP, "ARP reply says 192.168.7.1 is the device");
	CHECK(!memcmp(g_out + 32, HOST_MAC, 6) && g32(g_out + 38) == HOST_IP, "ARP target");
	p32(a + 24, NET_IP + 5);
	CHECK(dev_in(f, 42, 0) == 0, "ARP for another address ignored");

	// ping
	uint8_t icmp[40];
	memset(icmp, 0, sizeof icmp);
	icmp[0] = 8; p16(icmp + 4, 0x1234); p16(icmp + 6, 7);
	for (int i = 8; i < 40; i++) icmp[i] = (uint8_t)i;
	p16(icmp + 2, csum(icmp, 40, 0));
	memcpy(f + 34, icmp, 40);
	uint16_t len = mk_ip(f, DEV_MAC, HOST_IP, NET_IP, 1, 40);
	r = dev_in(f, len, 0);
	uint16_t l4;
	const uint8_t *p = check_ip(g_out, r, 1, &l4);
	CHECK(l4 == 40 && p[0] == 0 && csum(p, 40, 0) == 0 && !memcmp(p + 4, icmp + 4, 36), "echo reply");
	// Frames for another MAC or another IP are ignored.
	uint8_t other[6] = { 2, 0, 0, 0, 0, 9 };
	len = mk_ip(f, other, HOST_IP, NET_IP, 1, 40);
	CHECK(dev_in(f, len, 0) == 0, "frame for another MAC ignored");
	len = mk_ip(f, DEV_MAC, HOST_IP, NET_IP + 1, 1, 40);
	CHECK(dev_in(f, len, 0) == 0, "packet for another IP ignored");
}

// ---- DHCP ----

static uint16_t mk_dhcp(uint8_t *f, uint8_t type, uint32_t want, uint32_t server, uint32_t ciaddr)
{
	uint8_t d[320];
	memset(d, 0, sizeof d);
	d[0] = 1; d[1] = 1; d[2] = 6;
	p32(d + 4, 0xCAFEBABE);
	p16(d + 10, 0x8000);
	p32(d + 12, ciaddr);
	memcpy(d + 28, HOST_MAC, 6);
	p32(d + 236, 0x63825363);
	uint8_t *o = d + 240;
	*o++ = 53; *o++ = 1; *o++ = type;
	if (want) { *o++ = 50; *o++ = 4; p32(o, want); o += 4; }
	if (server) { *o++ = 54; *o++ = 4; p32(o, server); o += 4; }
	*o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 15; // asks for a router too
	*o++ = 255;
	return mk_udp(f, (const uint8_t *)"\xff\xff\xff\xff\xff\xff", ciaddr, 0xffffffff, 68, 67, d, 300);
}

// Find a DHCP option in a reply; returns its data or NULL.
static const uint8_t *dhcp_opt(const uint8_t *d, uint16_t dlen, uint8_t code, uint8_t *len)
{
	uint16_t i = 240;
	while (i < dlen && d[i] != 255) {
		if (d[i] == 0) { i++; continue; }
		if (d[i] == code) { *len = d[i + 1]; return d + i + 2; }
		i = (uint16_t)(i + 2 + d[i + 1]);
	}
	return 0;
}

static const uint8_t *dhcp_reply(uint16_t r, uint16_t *dlen)
{
	uint16_t l4;
	const uint8_t *u = check_ip(g_out, r, 17, &l4);
	CHECK(!memcmp(g_out, "\xff\xff\xff\xff\xff\xff", 6) && g32(g_out + 30) == 0xffffffff, "DHCP reply is broadcast");
	CHECK(g16(u) == 67 && g16(u + 2) == 68, "DHCP ports");
	*dlen = (uint16_t)(g16(u + 4) - 8);
	const uint8_t *d = u + 8;
	CHECK(*dlen >= 300 && d[0] == 2 && g32(d + 4) == 0xCAFEBABE && !memcmp(d + 28, HOST_MAC, 6) && g32(d + 236) == 0x63825363, "BOOTP reply fields");
	return d;
}

static void test_dhcp(void)
{
	setup();
	uint8_t f[400], ol;
	uint16_t dlen;
	const uint8_t *o;
	uint16_t r = dev_in(f, mk_dhcp(f, 1, 0, 0, 0), 0);
	CHECK(r > 0, "no reply to DISCOVER");
	const uint8_t *d = dhcp_reply(r, &dlen);
	o = dhcp_opt(d, dlen, 53, &ol);
	CHECK(o && o[0] == 2, "OFFER");
	CHECK(g32(d + 16) == NET_HOST_IP, "offers 192.168.7.2");
	o = dhcp_opt(d, dlen, 54, &ol); CHECK(o && g32(o) == NET_IP, "server id");
	o = dhcp_opt(d, dlen, 1, &ol);  CHECK(o && g32(o) == 0xffffff00, "netmask /24");
	o = dhcp_opt(d, dlen, 6, &ol);  CHECK(o && ol == 4 && g32(o) == NET_IP, "DNS server is 192.168.7.1");
	o = dhcp_opt(d, dlen, 51, &ol); CHECK(o && g32(o) == NET_LEASE_S, "lease time");
	o = dhcp_opt(d, dlen, 15, &ol); CHECK(o && ol == 3 && !memcmp(o, "hub", 3), "domain name");
	CHECK(!dhcp_opt(d, dlen, 3, &ol), "no router option: the host keeps its default route");
	CHECK(!dhcp_opt(d, dlen, 121, &ol) && !dhcp_opt(d, dlen, 249, &ol), "no classless routes either");

	r = dev_in(f, mk_dhcp(f, 3, NET_HOST_IP, NET_IP, 0), 0);
	d = dhcp_reply(r, &dlen);
	o = dhcp_opt(d, dlen, 53, &ol);
	CHECK(o && o[0] == 5 && g32(d + 16) == NET_HOST_IP, "ACK for 192.168.7.2");
	CHECK(!dhcp_opt(d, dlen, 3, &ol), "no router option in ACK");
	o = dhcp_opt(d, dlen, 6, &ol);  CHECK(o && g32(o) == NET_IP, "DNS in ACK");

	// Renewal: no server id, address in ciaddr.
	r = dev_in(f, mk_dhcp(f, 3, 0, 0, NET_HOST_IP), 0);
	d = dhcp_reply(r, &dlen);
	o = dhcp_opt(d, dlen, 53, &ol);
	CHECK(o && o[0] == 5, "renewal ACK");
	// A host asking to keep an address from some other network gets a NAK and starts over.
	r = dev_in(f, mk_dhcp(f, 3, 0x0A000017, 0, 0), 0);
	d = dhcp_reply(r, &dlen);
	o = dhcp_opt(d, dlen, 53, &ol);
	CHECK(o && o[0] == 6 && g32(d + 16) == 0, "NAK for a foreign address");
	// A request that names another server is not ours.
	CHECK(dev_in(f, mk_dhcp(f, 3, NET_HOST_IP, 0x0A000001, 0), 0) == 0, "request to another server ignored");
	r = dev_in(f, mk_dhcp(f, 8, 0, 0, NET_HOST_IP), 0);
	d = dhcp_reply(r, &dlen);
	o = dhcp_opt(d, dlen, 53, &ol);
	CHECK(o && o[0] == 5 && g32(d + 16) == 0 && !dhcp_opt(d, dlen, 51, &ol) && !dhcp_opt(d, dlen, 3, &ol), "INFORM ACK");
	CHECK(dev_in(f, mk_dhcp(f, 7, 0, 0, 0), 0) == 0, "RELEASE ignored");
	// Truncated options must not be read past the packet.
	uint16_t len = mk_dhcp(f, 1, 0, 0, 0);
	(void)len;
	uint8_t d2[241];
	memset(d2, 0, sizeof d2);
	d2[0] = 1; d2[1] = 1; d2[2] = 6; p32(d2 + 236, 0x63825363); d2[240] = 53;
	CHECK(dev_in(f, mk_udp(f, DEV_MAC, 0, 0xffffffff, 68, 67, d2, 241), 0) == 0, "truncated option");
}

// ---- DNS ----

static uint16_t mk_dns(uint8_t *f, const char *name, uint16_t qtype)
{
	uint8_t d[300];
	memset(d, 0, sizeof d);
	p16(d, 0xBEEF);
	p16(d + 2, 0x0100);
	p16(d + 4, 1);
	uint16_t i = 12;
	while (*name) {
		const char *dot = strchr(name, '.');
		size_t l = dot ? (size_t)(dot - name) : strlen(name);
		d[i++] = (uint8_t)l;
		memcpy(d + i, name, l);
		i = (uint16_t)(i + l);
		name += l + (dot ? 1 : 0);
	}
	d[i++] = 0;
	p16(d + i, qtype);
	p16(d + i + 2, 1);
	return mk_udp(f, DEV_MAC, HOST_IP, NET_IP, 40000, 53, d, (uint16_t)(i + 4));
}

// rcode, or -1 for no reply. *ip gets the A record (0 if none).
static int dns_ask(const char *name, uint16_t qtype, uint32_t *ip)
{
	uint8_t f[400];
	uint16_t qlen = mk_dns(f, name, qtype);
	uint16_t r = dev_in(f, qlen, 0);
	*ip = 0;
	if (!r) return -1;
	uint16_t l4;
	const uint8_t *u = check_ip(g_out, r, 17, &l4);
	CHECK(g16(u) == 53 && g16(u + 2) == 40000 && !memcmp(g_out, HOST_MAC, 6) && g32(g_out + 30) == HOST_IP, "DNS reply addressing");
	const uint8_t *d = u + 8;
	uint16_t dlen = (uint16_t)(g16(u + 4) - 8);
	uint16_t question = (uint16_t)(qlen - 42);
	CHECK(g16(d) == 0xBEEF && (g16(d + 2) & 0x8000) && g16(d + 4) == 1, "DNS header");
	CHECK(!memcmp(d + 12, f + 42 + 12, question - 12), "question echoed");
	if (g16(d + 6) == 1) {
		const uint8_t *a = d + question;
		CHECK(dlen == question + 16 && g16(a) == 0xC00C && g16(a + 2) == 1 && g16(a + 4) == 1 && g16(a + 10) == 4, "A record format");
		*ip = g32(a + 12);
	} else {
		CHECK(dlen == question, "no trailing data");
	}
	return g16(d + 2) & 15;
}

static void test_dns(void)
{
	setup();
	uint32_t ip;
	CHECK(dns_ask("usb.hub", 1, &ip) == 0 && ip == NET_IP, "usb.hub -> 192.168.7.1");
	CHECK(dns_ask("USB.Hub", 1, &ip) == 0 && ip == NET_IP, "case-insensitive");
	CHECK(dns_ask("anything.hub", 1, &ip) == 0 && ip == NET_IP, "*.hub -> 192.168.7.1");
	CHECK(dns_ask("a.b.hub", 1, &ip) == 0 && ip == NET_IP, "deeper names under .hub");
	CHECK(dns_ask("usb.hub", 255, &ip) == 0 && ip == NET_IP, "ANY");
	CHECK(dns_ask("usb.hub", 28, &ip) == 0 && ip == 0, "AAAA: no error, no data (browser does not wait)");
	CHECK(dns_ask("usb.hub", 65, &ip) == 0 && ip == 0, "HTTPS record: no data");
	CHECK(dns_ask("example.com", 1, &ip) == 5 && ip == 0, "other names REFUSED, never answered");
	CHECK(dns_ask("hub.example.com", 1, &ip) == 5, "hub as a non-final label");
	CHECK(dns_ask("usb.hubx", 1, &ip) == 5, "similar TLD");
	CHECK(dns_ask("1.7.168.192.in-addr.arpa", 12, &ip) == 5, "reverse lookup REFUSED");
	// Malformed: label runs past the packet, compression pointer in the question, a response.
	uint8_t f[400];
	uint8_t bad1[20] = { 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 40, 'a', 'b', 'c', 0, 0, 1, 0 };
	CHECK(dev_in(f, mk_udp(f, DEV_MAC, HOST_IP, NET_IP, 40000, 53, bad1, 20), 0) == 0, "label past end");
	uint8_t bad2[20] = { 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xC0, 12, 0, 1, 0, 1, 0, 0 };
	CHECK(dev_in(f, mk_udp(f, DEV_MAC, HOST_IP, NET_IP, 40000, 53, bad2, 20), 0) == 0, "pointer in question");
	uint16_t l = mk_dns(f, "usb.hub", 1);
	f[42 + 2] |= 0x80;
	p16(f + 40, 0); // checksum off after the edit
	CHECK(dev_in(f, l, 0) == 0, "responses are not answered");
	// Wrong UDP checksum is dropped.
	l = mk_dns(f, "usb.hub", 1);
	f[l - 1] ^= 1;
	CHECK(dev_in(f, l, 0) == 0, "bad UDP checksum dropped");
}

// ---- TCP client model ----

typedef struct {
	uint16_t sport;
	uint32_t iss, snd_nxt, rcv_nxt;
	bool established, fin_seen, fin_sent, fin_acked, reset;
	const char *req;
	uint16_t req_len;
	bool req_acked;
	uint8_t resp[20000];
	uint32_t resp_len;
	uint32_t t_last_tx;
	int loss;          // percent, both directions
	int ack_every;     // acknowledge every Nth data segment (delayed ACK)
	int unacked_segs;
	uint32_t now;
	uint32_t frames_from_dev;
} cli_t;

static bool lost(cli_t *c) { return c->loss && rand() % 100 < c->loss; }

// Handle one frame from the device. Returns the length of a frame to send back (in f), or 0.
static uint16_t cli_rx(cli_t *c, const uint8_t *in, uint16_t len, uint8_t *f)
{
	uint16_t l4;
	const uint8_t *t = check_ip(in, len, 6, &l4);
	CHECK(!memcmp(in, HOST_MAC, 6) && g32(in + 30) == HOST_IP, "TCP reply addressing");
	if (g16(t + 2) != c->sport) return 0;
	c->frames_from_dev++;
	uint8_t hl = (uint8_t)((t[12] >> 4) * 4), flags = t[13];
	uint32_t seq = g32(t + 4), ack = g32(t + 8);
	uint16_t dlen = (uint16_t)(l4 - hl);
	if (flags & 0x04) { c->reset = true; return 0; }
	if (flags & 0x02) {
		CHECK((flags & 0x10) && ack == c->iss + 1, "SYN-ACK acknowledges our SYN");
		CHECK(hl == 24 && t[20] == 2 && t[21] == 4 && g16(t + 22) == NET_TCP_MSS, "SYN-ACK carries MSS");
		if (!c->established) {
			c->established = true;
			c->rcv_nxt = seq + 1;
			c->snd_nxt = c->iss + 1;
		}
		c->t_last_tx = c->now;
		// ACK of the handshake together with the request, as browsers send it.
		return mk_tcp(f, c->sport, 80, c->iss + 1, c->rcv_nxt, 0x18, false, c->req, c->req_len);
	}
	if (!c->established) return 0;
	CHECK(flags & 0x10, "every segment after the handshake has ACK");
	uint32_t req_end = c->iss + 1 + c->req_len;
	if ((int32_t)(ack - req_end) >= 0) { c->req_acked = true; c->snd_nxt = req_end + (c->fin_sent ? 1 : 0); }
	if (c->fin_sent && ack == req_end + 1) c->fin_acked = true;
	CHECK((int32_t)(ack - (req_end + 1)) <= 0, "device acknowledged data we never sent");
	bool send_ack = false;
	if (dlen || (flags & 0x01)) {
		if (seq == c->rcv_nxt) {
			CHECK(c->resp_len + dlen <= sizeof c->resp, "response too long");
			CHECK(!c->fin_seen, "data after FIN");
			memcpy(c->resp + c->resp_len, t + hl, dlen);
			c->resp_len += dlen;
			c->rcv_nxt += dlen;
			if (flags & 0x01) { c->fin_seen = true; c->rcv_nxt++; send_ack = true; }
			if (++c->unacked_segs >= c->ack_every) send_ack = true;
		} else {
			send_ack = true; // duplicate ACK
		}
	}
	if (!send_ack) return 0;
	c->unacked_segs = 0;
	uint8_t fl = 0x10;
	uint32_t s = req_end;
	if (c->fin_seen && c->req_acked) { fl |= 0x01; c->fin_sent = true; } // close our side too
	c->t_last_tx = c->now;
	return mk_tcp(f, c->sport, 80, s, c->rcv_nxt, fl, false, 0, 0);
}

// Deliver a frame to the device and keep the exchange going until one side has nothing to say.
static void cli_exchange(cli_t *c, uint8_t *f, uint16_t len)
{
	while (len) {
		if (lost(c)) return;
		uint16_t r = dev_in(f, len, c->now);
		if (!r || lost(c)) return;
		len = cli_rx(c, g_out, r, f);
	}
}

static uint16_t g_port = 50000;

// Run one HTTP request to completion. Returns true when both sides closed cleanly.
static bool http(cli_t *c, const char *req, int loss, int ack_every, uint32_t max_ms)
{
	static uint8_t f[NET_FRAME_MAX];
	uint32_t now = c->now;
	memset(c, 0, sizeof *c);
	c->now = now;
	c->sport = g_port++;
	c->iss = (uint32_t)rand() * 2654435761u;
	c->req = req;
	c->req_len = (uint16_t)strlen(req);
	c->loss = loss;
	c->ack_every = ack_every;
	uint32_t t_end = c->now + max_ms;
	c->t_last_tx = c->now;
	g_web.now_ms = c->now;
	cli_exchange(c, f, mk_tcp(f, c->sport, 80, c->iss, 0, 0x02, true, 0, 0));
	while (c->now != t_end && !c->reset && !(c->fin_seen && c->fin_acked)) {
		c->now++;
		g_web.now_ms = c->now;
		for (int k = 0; k < 8; k++) {
			uint16_t r = dev_poll(c->now);
			if (!r) break;
			if (lost(c)) continue;
			cli_exchange(c, f, cli_rx(c, g_out, r, f));
		}
		// Client timers: delayed ACK after 40 ms, retransmission after 300 ms.
		if (c->established && c->unacked_segs && c->now - c->t_last_tx >= 40) {
			c->unacked_segs = 0;
			c->t_last_tx = c->now;
			cli_exchange(c, f, mk_tcp(f, c->sport, 80, c->iss + 1 + c->req_len, c->rcv_nxt, 0x10, false, 0, 0));
		}
		if (c->now - c->t_last_tx >= 300) {
			c->t_last_tx = c->now;
			uint16_t l;
			if (!c->established) l = mk_tcp(f, c->sport, 80, c->iss, 0, 0x02, true, 0, 0);
			else if (!c->req_acked) l = mk_tcp(f, c->sport, 80, c->iss + 1, c->rcv_nxt, 0x18, false, c->req, c->req_len);
			else if (c->fin_sent) l = mk_tcp(f, c->sport, 80, c->iss + 1 + c->req_len, c->rcv_nxt, 0x11, false, 0, 0);
			else l = mk_tcp(f, c->sport, 80, c->iss + 1 + c->req_len, c->rcv_nxt, 0x10, false, 0, 0);
			cli_exchange(c, f, l);
		}
	}
	return c->fin_seen && c->fin_acked && !c->reset;
}

// Connections still doing something (closed ones that only linger do not count).
static int conns_in_use(void)
{
	int n = 0;
	for (int i = 0; i < NET_TCP_CONNS; i++) n += g_net.conn[i].state != TCP_FREE && g_net.conn[i].state != TCP_DONE;
	return n;
}

static int conns_held(void)
{
	int n = 0;
	for (int i = 0; i < NET_TCP_CONNS; i++) n += g_net.conn[i].state != TCP_FREE;
	return n;
}

#define HDRS "Host: usb.hub\r\nUser-Agent: test\r\nAccept: */*\r\n"
#define GET(path) "GET " path " HTTP/1.1\r\n" HDRS "\r\n"
#define POST(path) "POST " path " HTTP/1.1\r\n" HDRS "X-Hub: 1\r\nContent-Length: 0\r\n\r\n"

// Split a response: status code, body pointer/length; checks Content-Length.
static int parse(cli_t *c, const char **body, uint32_t *blen)
{
	c->resp[c->resp_len] = 0;
	const char *r = (const char *)c->resp;
	const char *sep = strstr(r, "\r\n\r\n");
	CHECK(sep && !strncmp(r, "HTTP/1.1 ", 9), "response has a status line and header end");
	if (!sep) { *body = r; *blen = 0; return -1; }
	*body = sep + 4;
	*blen = c->resp_len - (uint32_t)(*body - r);
	const char *cl = strstr(r, "Content-Length: ");
	CHECK(cl && cl < sep && (uint32_t)atoi(cl + 16) == *blen, "Content-Length matches body (%u)", *blen);
	CHECK(strstr(r, "Connection: close") != 0, "Connection: close");
	return atoi(r + 9);
}

static long json_int(const char *body, const char *key)
{
	char k[40];
	snprintf(k, sizeof k, "\"%s\":", key);
	const char *p = strstr(body, k);
	return p ? atol(p + strlen(k)) : -999;
}

static void test_http_basic(void)
{
	setup();
	static cli_t c;
	c.now = 1000;
	const char *body;
	uint32_t blen;
	CHECK(http(&c, GET("/"), 0, 1, 5000), "GET / completes");
	CHECK(c.resp_len == sizeof k_page && !memcmp(c.resp, k_page, sizeof k_page), "page delivered byte for byte (%u bytes)", c.resp_len);
	CHECK(parse(&c, &body, &blen) == 200 && strstr((const char *)c.resp, "text/html") && strstr(body, "</html>"), "page is HTML");
	CHECK(conns_in_use() == 0, "connection released after close");
	CHECK(http(&c, GET("/index.html"), 0, 2, 5000) && c.resp_len == sizeof k_page, "GET /index.html, delayed ACKs");

	g_app.cc_valid = true; g_app.cc_stable = CC_3A0; g_app.budget_ports = 4;
	g_web.cc1 = CC_3A0; g_web.permit_mask = 0x5; g_web.hub_pwr_req = true;
	CHECK(http(&c, GET("/api/status"), 0, 1, 5000), "GET /api/status completes");
	CHECK(c.resp_len == WEB_STATUS_LEN, "status reply has the fixed length (%u)", c.resp_len);
	CHECK(parse(&c, &body, &blen) == 200 && strstr((const char *)c.resp, "application/json"), "status is JSON");
	CHECK(body[0] == '{' && strstr(body, "]}"), "JSON complete");
	CHECK(json_int(body, "cc") == 3 && json_int(body, "ma") == 3000 && json_int(body, "budget") == 4, "CC readout: %s", body);
	CHECK(json_int(body, "follow_pwren") == FOLLOW_HUB_PWREN && json_int(body, "oc_report") == HUB_OC_REPORT, "config defaults");
	CHECK(strstr(body, "\"ports\":[{\"en\":1,\"on\":1,") && strstr(body, "},{\"en\":1,\"on\":0,"), "per-port state");

	CHECK(http(&c, GET("/nope"), 0, 1, 5000) && parse(&c, &body, &blen) == 404, "404");
	CHECK(http(&c, "DELETE / HTTP/1.1\r\n" HDRS "\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 405, "405");
	CHECK(http(&c, "OPTIONS /api/port HTTP/1.1\r\n" HDRS "\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 405, "CORS preflight refused");
	CHECK(!strstr((const char *)c.resp, "Access-Control"), "no CORS headers");
	CHECK(http(&c, "\x16\x03\x01garbage", 0, 1, 5000) && parse(&c, &body, &blen) == 400, "400 for junk");
	CHECK(http(&c, "GET /api/status", 0, 1, 5000) && parse(&c, &body, &blen) == 400, "400 for a cut request line");
	CHECK(http(&c, GET("/api/port?port=1&on=0"), 0, 1, 5000) && parse(&c, &body, &blen) == 405, "GET cannot change state");
	CHECK(g_app.cfg.user_mask == 0xf, "nothing changed");
	CHECK(conns_in_use() == 0, "all connections released");
}

static void test_api(void)
{
	setup();
	static cli_t c;
	const char *body;
	uint32_t blen;
	CHECK(http(&c, POST("/api/port?port=3&on=0"), 0, 1, 5000) && parse(&c, &body, &blen) == 200, "POST /api/port");
	CHECK(g_app.cfg.user_mask == 0xb, "port 3 switched off (mask %x)", g_app.cfg.user_mask);
	CHECK(strstr(body, "{\"en\":0,"), "reply shows the new state");
	CHECK(http(&c, POST("/api/port?on=1&port=3"), 0, 1, 5000) && g_app.cfg.user_mask == 0xf, "port 3 back on, parameters in any order");
	CHECK(http(&c, POST("/api/port?port=1&on=0"), 0, 1, 5000) && g_app.cfg.user_mask == 0xe, "port 1 off");
	CHECK(http(&c, POST("/api/port?port=4&on=0"), 0, 1, 5000) && g_app.cfg.user_mask == 0x6, "port 4 off");
	const char *bad[] = { POST("/api/port?port=0&on=1"), POST("/api/port?port=5&on=1"), POST("/api/port?port=1&on=2"),
		POST("/api/port?port=1"), POST("/api/port"), POST("/api/port?port=x&on=1"), POST("/api/port?port=-1&on=1"),
		POST("/api/port?port=1111111&on=1"), POST("/api/port?xport=1&on=1"), POST("/api/config"), POST("/api/config?follow_pwren=2") };
	for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		CHECK(http(&c, bad[i], 0, 1, 5000) && parse(&c, &body, &blen) == 400, "400 for bad parameters #%u", i);
		CHECK(g_app.cfg.user_mask == 0x6, "bad request changed nothing");
	}
	CHECK(http(&c, POST("/api/config?follow_pwren=0"), 0, 1, 5000) && !g_app.cfg.follow_pwren && g_app.cfg.oc_report == HUB_OC_REPORT, "follow_pwren off");
	CHECK(http(&c, POST("/api/config?oc_report=0&follow_pwren=1"), 0, 1, 5000) && g_app.cfg.follow_pwren && !g_app.cfg.oc_report, "both settings");
	CHECK(parse(&c, &body, &blen) == 200 && json_int(body, "oc_report") == 0 && json_int(body, "follow_pwren") == 1, "reply shows settings");

	g_app.port[2].state = PORT_BACKOFF; g_app.port[2].fault_count = 4; g_app.port[2].faults_total = 9;
	CHECK(http(&c, POST("/api/clear"), 0, 1, 5000) && parse(&c, &body, &blen) == 200, "POST /api/clear");
	CHECK(g_app.port[2].state == PORT_OFF && g_app.port[2].fault_count == 0 && g_app.port[2].faults_total == 0, "faults cleared");

	// Requests another site could make are refused and change nothing.
	CHECK(http(&c, "POST /api/bootloader HTTP/1.1\r\n" HDRS "Content-Length: 0\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 403, "POST without X-Hub refused");
	CHECK(http(&c, "POST /api/bootloader HTTP/1.1\r\nHost: evil.example\r\nX-Hub: 1\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 403, "foreign Host refused");
	CHECK(http(&c, "GET / HTTP/1.1\r\nHost: evil.example\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 403, "foreign Host refused for GET");
	CHECK(http(&c, "GET / HTTP/1.0\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 403, "no Host refused");
	CHECK(http(&c, "POST /api/bootloader HTTP/1.1\r\nHost: usb.hub.evil.example\r\nX-Hub: 1\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 403, "look-alike Host refused");
	CHECK(!g_web.bootloader_req, "bootloader not requested");
	const char *hosts[] = { "usb.hub", "USB.HUB", "usb.hub:80", "192.168.7.1", "192.168.7.1:80", "x.hub", "usb.hub." };
	for (unsigned i = 0; i < sizeof hosts / sizeof hosts[0]; i++) {
		char req[200];
		snprintf(req, sizeof req, "GET /api/status HTTP/1.1\r\nhost:%s\r\n\r\n", hosts[i]);
		CHECK(http(&c, req, 0, 1, 5000) && parse(&c, &body, &blen) == 200, "Host %s accepted", hosts[i]);
	}
	c.now = 777000;
	CHECK(http(&c, "POST /api/bootloader HTTP/1.1\r\nhost: usb.hub\r\nx-hub: 1\r\n\r\n", 0, 1, 5000) && parse(&c, &body, &blen) == 200, "POST /api/bootloader");
	CHECK(g_web.bootloader_req && g_web.bootloader_req_ms - 777000 < 50, "bootloader requested");
	CHECK(json_int(body, "boot") == 1, "reply says so");
	CHECK(http(&c, POST("/api/nope"), 0, 1, 5000) && parse(&c, &body, &blen) == 404, "unknown POST 404");
	CHECK(conns_in_use() == 0, "all connections released");
}

static void test_status_worst_case(void)
{
	setup();
	g_web.now_ms = 0xffffffff;
	g_app.cc_valid = true; g_app.cc_stable = CC_3A0; g_app.budget_ports = 4;
	g_web.cc1 = g_web.cc2 = 3; g_web.hub_pwr_req = g_web.hub_oc = true; g_web.fault_raw = 0xf; g_web.permit_mask = 0xf;
	g_web.bootloader_req = true;
	for (int i = 0; i < 4; i++) {
		g_app.port[i].state = PORT_BACKOFF;
		g_app.port[i].faults_total = 0xffffffff;
		g_app.port[i].since_ms = 0xffffffff;
		g_app.port[i].backoff_ms = BACKOFF_MAX_MS;
	}
	char buf[WEB_STATUS_LEN + 1];
	web_read(&g_web, WEB_STATUS, 0, (uint8_t *)buf, WEB_STATUS_LEN);
	buf[WEB_STATUS_LEN] = 0;
	const char *end = strstr(buf, "]}");
	CHECK(end != 0, "longest status still fits %d bytes", WEB_STATUS_LEN);
	if (end) printf("  status reply: %d of %d bytes used at worst\n", (int)(end + 2 - buf), WEB_STATUS_LEN);
	CHECK(WEB_STATUS_LEN <= NET_TCP_MSS_MIN, "status fits one minimum-size segment");
	// Reading by offset gives the same bytes.
	char part[100];
	web_read(&g_web, WEB_STATUS, 200, (uint8_t *)part, 100);
	CHECK(!memcmp(part, buf + 200, 100), "offset read");
	for (uint8_t res = 0; res < WEB_RES_COUNT; res++) {
		uint8_t tmp[64];
		memset(tmp, 0x55, sizeof tmp);
		web_read(&g_web, res, web_length(res), tmp, 32);          // at the end: nothing
		web_read(&g_web, res, web_length(res) + 1000, tmp, 32);   // past the end: nothing
		CHECK(tmp[40] == 0x55, "read past end stays in bounds");
	}
}

static void test_tcp_reset_closed_ports(void)
{
	setup();
	uint8_t f[200];
	uint16_t l4;
	const uint16_t ports[] = { 443, 8080, 22, 81, 1, 65535 };
	for (unsigned i = 0; i < sizeof ports / sizeof ports[0]; i++) {
		uint16_t r = dev_in(f, mk_tcp(f, 51000, ports[i], 0x11223344, 0, 0x02, true, 0, 0), 5);
		CHECK(r > 0, "SYN to closed port %u answered at once", ports[i]);
		const uint8_t *t = check_ip(g_out, r, 6, &l4);
		CHECK(g16(t) == ports[i] && g16(t + 2) == 51000, "RST comes from port %u", ports[i]);
		CHECK(t[13] == 0x14 && g32(t + 8) == 0x11223345 && g32(t + 4) == 0, "RST+ACK acknowledging the SYN");
		CHECK(l4 == 20, "no payload");
	}
	CHECK(conns_in_use() == 0, "closed ports use no connection slots");
	// A stray ACK / data for a connection that does not exist: RST with seq = their ack.
	uint16_t r = dev_in(f, mk_tcp(f, 51001, 80, 100, 0xAABBCCDD, 0x18, false, "x", 1), 5);
	const uint8_t *t = check_ip(g_out, r, 6, &l4);
	CHECK(r && t[13] == 0x04 && g32(t + 4) == 0xAABBCCDD, "RST for a stray segment");
	CHECK(dev_in(f, mk_tcp(f, 51001, 80, 100, 0, 0x04, false, 0, 0), 5) == 0, "never answer a RST");
	// Bad TCP checksum: dropped, not reset.
	uint16_t len = mk_tcp(f, 51002, 443, 1, 0, 0x02, false, 0, 0);
	f[len - 1] ^= 0x40;
	CHECK(dev_in(f, len, 5) == 0, "bad TCP checksum dropped");
}

static void test_tcp_table(void)
{
	setup();
	uint8_t f[200];
	// More SYNs than slots: the extra one is dropped (the client retries), not reset.
	for (int i = 0; i < NET_TCP_CONNS; i++)
		CHECK(dev_in(f, mk_tcp(f, (uint16_t)(52000 + i), 80, 1000, 0, 0x02, true, 0, 0), 0) > 0, "SYN %d accepted", i);
	CHECK(dev_in(f, mk_tcp(f, 52099, 80, 1000, 0, 0x02, true, 0, 0), 0) == 0, "SYN beyond the table dropped");
	CHECK(conns_in_use() == NET_TCP_CONNS, "table full");
	// A repeated SYN gets the same SYN-ACK and no second slot.
	uint16_t r = dev_in(f, mk_tcp(f, 52000, 80, 1000, 0, 0x02, true, 0, 0), 1);
	CHECK(r && g_out[47] == 0x12 && conns_in_use() == NET_TCP_CONNS, "repeated SYN");
	// Half-open connections are retried, then reset and freed.
	int synacks = 0, rsts = 0;
	for (uint32_t now = 1; now < 20000; now++) {
		while ((r = dev_poll(now)) != 0) {
			if (g_out[47] == 0x12) synacks++;
			if (g_out[47] & 0x04) rsts++;
		}
	}
	CHECK(synacks >= NET_TCP_CONNS * 3, "SYN-ACK retransmitted (%d)", synacks);
	CHECK(rsts == NET_TCP_CONNS && conns_in_use() == 0, "half-open connections reset and freed (%d resets)", rsts);
	// A connection that stalls mid-request (no data ever) is reset after the idle time.
	static cli_t c;
	c.now = 30000;
	dev_in(f, mk_tcp(f, 53000, 80, 5000, 0, 0x02, true, 0, 0), c.now);
	uint32_t iss = g32(g_out + 38);
	dev_in(f, mk_tcp(f, 53000, 80, 5001, iss + 1, 0x10, false, 0, 0), c.now);
	CHECK(conns_in_use() == 1 && g_net.conn[0].state + g_net.conn[1].state + g_net.conn[2].state + g_net.conn[3].state + g_net.conn[4].state + g_net.conn[5].state == TCP_OPEN, "open, idle");
	rsts = 0;
	for (uint32_t now = c.now; now < c.now + NET_TCP_IDLE_MS + 100; now++)
		while ((r = dev_poll(now)) != 0) rsts += (g_out[47] & 0x04) != 0;
	CHECK(rsts == 1 && conns_in_use() == 0, "idle connection reset");
	// Port reuse: a new SYN on the tuple of a lingering connection starts fresh.
	c.now = 60000;
	CHECK(http(&c, GET("/api/status"), 0, 1, 5000), "request before reuse");
	g_port--;
	CHECK(http(&c, GET("/api/status"), 0, 1, 5000) && c.resp_len == WEB_STATUS_LEN, "same source port again");
	// Client closes without sending anything: we close too.
	dev_in(f, mk_tcp(f, 54000, 80, 7000, 0, 0x02, true, 0, 0), c.now);
	iss = g32(g_out + 38);
	r = dev_in(f, mk_tcp(f, 54000, 80, 7001, iss + 1, 0x11, false, 0, 0), c.now);
	CHECK(r && (g_out[47] & 0x11) == 0x11 && g32(g_out + 42) == 7002, "FIN answered with FIN+ACK");
	r = dev_in(f, mk_tcp(f, 54000, 80, 7002, iss + 2, 0x10, false, 0, 0), c.now);
	CHECK(conns_in_use() == 0, "closed without a request");
	// Request split over two segments: answered from the first, the rest acknowledged and dropped.
	dev_in(f, mk_tcp(f, 54001, 80, 9000, 0, 0x02, true, 0, 0), c.now);
	iss = g32(g_out + 38);
	const char *p1 = "GET /api/status HTTP/1.1\r\nHost: usb.hub\r\n", *p2 = "X-Long: yes\r\n\r\n";
	r = dev_in(f, mk_tcp(f, 54001, 80, 9001, iss + 1, 0x18, false, p1, (uint16_t)strlen(p1)), c.now);
	CHECK(r == 54 + WEB_STATUS_LEN && (g_out[47] & 0x01), "answered from the first segment, FIN on the last");
	r = dev_in(f, mk_tcp(f, 54001, 80, 9001 + (uint32_t)strlen(p1), iss + 1, 0x18, false, p2, (uint16_t)strlen(p2)), c.now);
	CHECK(r == 54 && g32(g_out + 42) == 9001 + strlen(p1) + strlen(p2), "rest of the request acknowledged");
}

static void test_tcp_loss(void)
{
	static cli_t c;
	const char *body;
	uint32_t blen;
	int done = 0, total = 0;
	uint32_t rtx0;
	srand(4242);
	setup();
	c.now = 5;
	rtx0 = g_net.tcp_rtx;
	for (int loss = 5; loss <= 30; loss += 5) {
		for (int k = 0; k < 60; k++) {
			total++;
			int ack_every = 1 + k % 3;
			if (k % 2) {
				if (!http(&c, GET("/"), loss, ack_every, 120000)) { if (getenv("DBG")) printf("  fail loss=%d page reset=%d est=%d reqack=%d fin=%d finack=%d len=%u t=%u\n", loss, c.reset, c.established, c.req_acked, c.fin_seen, c.fin_acked, c.resp_len, c.now); continue; }
				done++;
				CHECK(c.resp_len == sizeof k_page && !memcmp(c.resp, k_page, sizeof k_page), "page intact with %d%% loss", loss);
			} else {
				if (!http(&c, GET("/api/status"), loss, ack_every, 120000)) { if (getenv("DBG")) printf("  fail loss=%d status reset=%d est=%d reqack=%d fin=%d finack=%d len=%u\n", loss, c.reset, c.established, c.req_acked, c.fin_seen, c.fin_acked, c.resp_len); continue; }
				done++;
				CHECK(c.resp_len == WEB_STATUS_LEN && parse(&c, &body, &blen) == 200 && strstr(body, "]}"), "status intact with %d%% loss", loss);
			}
			// Let lingering state time out between requests.
			for (uint32_t t = 0; t < NET_TCP_IDLE_MS + 4000; t++) { c.now++; while (dev_poll(c.now)) {} }
			CHECK(conns_held() == 0, "no leaked connection after a lossy exchange");
		}
	}
	printf("  loss runs: %d of %d requests completed at 5..30%% loss, %u retransmissions\n", done, total, (unsigned)(g_net.tcp_rtx - rtx0));
	CHECK(done >= total * 9 / 10, "at least 90%% of lossy requests complete (%d/%d)", done, total);
	// A POST whose reply is lost must not run its action twice.
	setup();
	c.now = 5;
	for (int k = 0; k < 200; k++) {
		uint8_t before = g_app.cfg.user_mask;
		bool ok = http(&c, (k & 1) ? POST("/api/port?port=2&on=1") : POST("/api/port?port=2&on=0"), 25, 1, 60000);
		uint8_t want = (k & 1) ? (before | 2) : (before & ~2);
		CHECK(g_app.cfg.user_mask == want || (!ok && g_app.cfg.user_mask == before), "POST applied at most once and correctly");
		for (uint32_t t = 0; t < NET_TCP_IDLE_MS + 4000; t++) { c.now++; while (dev_poll(c.now)) {} }
	}
}

// Six clients at once, interleaved frame by frame.
static void test_tcp_parallel(void)
{
	setup();
	uint8_t f[NET_FRAME_MAX];
	enum { N = NET_TCP_CONNS };
	static uint8_t got[N][8000];
	uint32_t glen[N] = {0}, rcv[N], iss[N];
	bool fin[N] = {0};
	const char *req = GET("/");
	for (int i = 0; i < N; i++) {
		uint16_t r = dev_in(f, mk_tcp(f, (uint16_t)(56000 + i), 80, 100 * (uint32_t)i, 0, 0x02, true, 0, 0), 0);
		CHECK(r > 0, "SYN-ACK %d", i);
		iss[i] = g32(g_out + 38);
		rcv[i] = iss[i] + 1;
	}
	uint32_t now = 1;
	// Requests go in; replies are collected from net_input and net_poll alike.
	for (int step = 0; step < 4000; step++, now++) {
		uint16_t r = 0;
		if (step < N) r = dev_in(f, mk_tcp(f, (uint16_t)(56000 + step), 80, 100 * (uint32_t)step + 1, iss[step] + 1, 0x18, false, req, (uint16_t)strlen(req)), now);
		for (int guard = 0; guard < 50; guard++) {
			if (!r) r = dev_poll(now);
			if (!r) break;
			uint16_t l4;
			const uint8_t *t = check_ip(g_out, r, 6, &l4);
			int i = g16(t + 2) - 56000;
			r = 0;
			if (i < 0 || i >= N) { CHECK(0, "frame for unknown client"); continue; }
			uint16_t dl = (uint16_t)(l4 - 20);
			if (g32(t + 4) != rcv[i]) continue;
			memcpy(got[i] + glen[i], t + 20, dl);
			glen[i] += dl;
			rcv[i] += dl;
			uint8_t fl = 0x10;
			if (t[13] & 0x01) { fin[i] = true; rcv[i]++; fl = 0x11; }
			r = dev_in(f, mk_tcp(f, (uint16_t)(56000 + i), 80, 100 * (uint32_t)i + 1 + (uint32_t)strlen(req), rcv[i], fl, false, 0, 0), now);
		}
	}
	for (int i = 0; i < N; i++)
		CHECK(fin[i] && glen[i] == sizeof k_page && !memcmp(got[i], k_page, sizeof k_page), "parallel client %d got the whole page (%u)", i, glen[i]);
	CHECK(conns_in_use() == 0, "all released");
}

// Random and mutated frames: nothing may crash, overrun, or leak (ASan/UBSan are on).
static void test_fuzz(void)
{
	setup();
	srand(99);
	static uint8_t f[NET_FRAME_MAX + 8];
	uint8_t seeds[8][NET_FRAME_MAX];
	uint16_t slen[8];
	slen[0] = mk_dhcp(seeds[0], 1, 0, 0, 0);
	slen[1] = mk_dns(seeds[1], "usb.hub", 1);
	slen[2] = mk_tcp(seeds[2], 50001, 80, 1, 0, 0x02, true, 0, 0);
	slen[3] = mk_tcp(seeds[3], 50001, 80, 2, 0, 0x18, false, GET("/"), (uint16_t)strlen(GET("/")));
	slen[4] = mk_tcp(seeds[4], 50002, 443, 1, 0, 0x02, true, 0, 0);
	slen[5] = mk_dhcp(seeds[5], 3, NET_HOST_IP, NET_IP, 0);
	slen[6] = mk_tcp(seeds[6], 50001, 80, 2, 0, 0x18, false, POST("/api/port?port=1&on=0"), (uint16_t)strlen(POST("/api/port?port=1&on=0")));
	slen[7] = mk_dns(seeds[7], "example.com", 28);
	uint32_t now = 0, replies = 0;
	for (int k = 0; k < 1500000; k++) {
		uint16_t len;
		int mode = rand() % 10;
		if (mode == 0) {
			len = (uint16_t)(rand() % (NET_FRAME_MAX + 8));
			for (uint16_t i = 0; i < len; i++) f[i] = (uint8_t)rand();
		} else {
			int s = rand() % 8;
			len = slen[s];
			memcpy(f, seeds[s], len);
			int flips = rand() % 4;
			for (int j = 0; j < flips; j++) f[14 + rand() % (len - 14)] = (uint8_t)rand();
			if (mode < 4) len = (uint16_t)(rand() % (len + 1)); // truncate
			if (mode >= 7 && len >= 54 && f[23] == 6) {
				// Keep TCP checksums valid so the state machine itself gets fuzzed.
				f[38 + rand() % 8] = (uint8_t)rand();
				f[47] = (uint8_t)rand();
				p16(f + 50, 0);
				uint16_t l4 = (uint16_t)(g16(f + 16) - 20);
				if (34 + l4 <= len) p16(f + 50, csum(f + 34, l4, pseudo(g32(f + 26), g32(f + 30), 6, l4)));
			}
		}
		// Copy to an exact-size heap block so any over-read is caught.
		uint8_t *exact = malloc(len ? len : 1);
		memcpy(exact, f, len);
		now += (uint32_t)(rand() % 50);
		if (dev_in(exact, len, now)) replies++;
		free(exact);
		if (rand() % 4 == 0) while (dev_poll(now)) replies++;
	}
	CHECK(replies > 1000, "fuzzing exercised reply paths (%u)", (unsigned)replies);
	// The request parser alone, with arbitrary bytes and lengths.
	for (int k = 0; k < 300000; k++) {
		uint16_t len = (uint16_t)(rand() % 300);
		uint8_t *r = malloc(len ? len : 1);
		const char *base = POST("/api/config?follow_pwren=1&oc_report=0");
		for (uint16_t i = 0; i < len; i++) r[i] = (rand() % 3) ? (uint8_t)base[i % strlen(base)] : (uint8_t)rand();
		uint8_t res = web_request(&g_web, r, len);
		CHECK(res < WEB_RES_COUNT, "valid response id");
		free(r);
	}
}

int main(void)
{
	test_ncm();
	test_arp_icmp();
	test_dhcp();
	test_dns();
	test_tcp_reset_closed_ports();
	test_http_basic();
	test_api();
	test_status_worst_case();
	test_tcp_table();
	test_tcp_parallel();
	test_tcp_loss();
	test_fuzz();
	printf("%s: %d checks, %d failures\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
	return g_fail != 0;
}
