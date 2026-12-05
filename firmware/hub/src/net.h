// Minimal IPv4 stack for the control panel: ARP, ICMP echo, a one-lease DHCP server, a DNS
// responder and a small TCP serving HTTP on port 80. Pure code: one Ethernet frame in, at most
// one frame out, no heap and no buffering (responses are re-read from web.c by offset).
#ifndef HUB_NET_H
#define HUB_NET_H

#include <stdint.h>
#include <stdbool.h>
#include "web.h"

#define NET_FRAME_MAX 1514
#define NET_TCP_CONNS 6
#define NET_TCP_MSS 1460
#define NET_TCP_MSS_MIN 536
#define NET_TCP_AHEAD 4          // segments sent ahead of the last acknowledgement
#define NET_TCP_WINDOW 5840
#define NET_TCP_RTO_MS 250       // doubles per retry up to NET_TCP_RTO_MAX_MS
#define NET_TCP_RTO_MAX_MS 2000
#define NET_TCP_RETRIES 6
#define NET_TCP_IDLE_MS 10000    // a connection with no progress this long is reset
#define NET_TCP_LINGER_MS 2000    // a closed connection is kept this long to re-acknowledge a repeated FIN

enum { TCP_FREE = 0, TCP_SYN_RCVD, TCP_OPEN, TCP_SEND, TCP_CLOSING, TCP_DONE };

typedef struct {
	uint8_t state;
	uint8_t retries;
	uint8_t res;            // web.c response being sent
	bool peer_fin;
	uint8_t mac[6];
	uint16_t rport;
	uint16_t mss;
	uint16_t snd_wnd;
	uint32_t rip;
	uint32_t iss;
	uint32_t snd_una, snd_nxt, snd_max;
	uint32_t rcv_nxt;
	uint32_t resp_len;      // response bytes; our FIN follows them
	uint32_t t_progress;    // last valid segment from the peer
	uint32_t t_rtx;         // retransmission timer start
} tcp_conn_t;

typedef struct {
	uint8_t mac[6];
	web_t *web;
	uint32_t iss_seed;
	uint16_t ip_id;
	uint8_t rr;
	tcp_conn_t conn[NET_TCP_CONNS];
	// Counters, for debugging and tests.
	uint32_t rx_frames, rx_dropped, tx_frames, tcp_rst_sent, tcp_rtx;
} net_t;

void net_init(net_t *n, const uint8_t mac[6], web_t *web);
// Handle one received Ethernet frame. Returns the length of the reply written to out (0: none).
// out must hold NET_FRAME_MAX bytes and not overlap frame.
uint16_t net_input(net_t *n, const uint8_t *frame, uint16_t len, uint8_t *out, uint32_t now_ms);
// Timers and pending TCP data. Returns the length of a frame written to out (0: nothing to send).
uint16_t net_poll(net_t *n, uint8_t *out, uint32_t now_ms);

#endif
