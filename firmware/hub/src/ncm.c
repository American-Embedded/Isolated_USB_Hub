#include "ncm.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static bool ndp_ok(const uint8_t *ntb, uint16_t len, uint16_t ndp)
{
	if (ndp < 12 || (ndp & 3) || (uint32_t)ndp + 8 > len) return false;
	const uint8_t *p = ntb + ndp;
	// "NCM0": no CRC. "NCM1" (CRC appended) is never negotiated.
	if (p[0] != 'N' || p[1] != 'C' || p[2] != 'M' || p[3] != '0') return false;
	uint16_t l = rd16(p + 4);
	return l >= 16 && (uint32_t)ndp + l <= len;
}

bool ncm_begin(const uint8_t *ntb, uint16_t len, ncm_iter_t *it)
{
	if (len < 12 + 16) return false;
	if (ntb[0] != 'N' || ntb[1] != 'C' || ntb[2] != 'M' || ntb[3] != 'H') return false;
	if (rd16(ntb + 4) != 12) return false;
	uint16_t block = rd16(ntb + 8);
	if (block > len) return false;
	it->ndp = rd16(ntb + 10);
	it->idx = 0;
	it->hops = 0;
	return ndp_ok(ntb, len, it->ndp);
}

bool ncm_next(const uint8_t *ntb, uint16_t len, ncm_iter_t *it, uint16_t *off, uint16_t *dlen)
{
	for (;;) {
		const uint8_t *ndp = ntb + it->ndp;
		uint16_t ndp_len = rd16(ndp + 4);
		uint32_t e = 8u + 4u * it->idx;
		uint16_t o = 0, l = 0;
		if (e + 4 <= ndp_len) {
			o = rd16(ndp + e);
			l = rd16(ndp + e + 2);
		}
		if (o == 0 || l == 0) {
			// End of this NDP: follow the chain.
			uint16_t next = rd16(ndp + 6);
			if (next == 0 || ++it->hops > 8 || !ndp_ok(ntb, len, next)) return false;
			it->ndp = next;
			it->idx = 0;
			continue;
		}
		it->idx++;
		if (o < 12 || (uint32_t)o + l > len) return false;
		if (l < 14 || l > NCM_FRAME_MAX) continue;
		*off = o;
		*dlen = l;
		return true;
	}
}

uint16_t ncm_wrap(uint8_t *ntb, uint16_t frame_len, uint16_t seq)
{
	uint16_t total = (uint16_t)(NCM_TX_HDR + frame_len);
	if ((total & 63) == 0) ntb[total++] = 0; // padding inside the block instead of a zero-length packet
	ntb[0] = 'N'; ntb[1] = 'C'; ntb[2] = 'M'; ntb[3] = 'H';
	wr16(ntb + 4, 12);
	wr16(ntb + 6, seq);
	wr16(ntb + 8, total);
	wr16(ntb + 10, 12);
	ntb[12] = 'N'; ntb[13] = 'C'; ntb[14] = 'M'; ntb[15] = '0';
	wr16(ntb + 16, 16);
	wr16(ntb + 18, 0);
	wr16(ntb + 20, NCM_TX_HDR);
	wr16(ntb + 22, frame_len);
	wr16(ntb + 24, 0);
	wr16(ntb + 26, 0);
	return total;
}
