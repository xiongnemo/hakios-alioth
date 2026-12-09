/* Host test: cc -std=c11 -Wall -Wextra -o /tmp/test-servreg test-servreg.c && /tmp/test-servreg */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../overlays/xnu/files/bsd/dev/alioth_servreg.inc"

static uint32_t
lookup(const char *name, uint32_t offset, uint8_t *out, uint32_t room)
{
	uint8_t req[96] = {0, 0x34, 0x12, 0x21, 0, 0, 0};
	uint32_t n = 7 + cbd_tlv(req + 7, sizeof(req) - 7, 1, (const uint8_t *)name, strlen(name));
	if (offset) n += cbd_tlv_u32(req + n, sizeof(req) - n, 0x10, offset);
	cbd_wr16(req + 5, n - 7);
	return hakios_servreg_build_reply(req, n, out, room, NULL, 0, NULL);
}

int
main(void)
{
	/* Vendor GET_DOMAIN_LIST response: in TLV 0x11 the two-byte length precedes the two-byte revision. */
	static const uint8_t audio[] =
	    "\x02\x34\x12\x21\x00\x30\x00" "\x02\x04\x00\x00\x00\x00\x00"
	    "\x10\x02\x00\x01\x00" "\x11\x02\x00\x01\x00" "\x12\x1c\x00\x01"
	    "\x11" "msm/adsp/audio_pd" "\x4a\x00\x00\x00" "\x00\x00\x00\x00\x00";
	uint8_t out[512];
	uint32_t n = lookup("avs/audio", 0, out, sizeof(audio) - 1);
	assert(n == sizeof(audio) - 1 && memcmp(out, audio, n) == 0);
	memset(out, 0xaa, sizeof(out));
	assert(lookup("avs/audio", 0, out, n - 1) == 0 && out[n - 1] == 0xaa);

	for (unsigned skip = 0; skip <= 7; skip++) {
		uint32_t len = 0;
		n = lookup("tms/servreg", skip, out, sizeof(out));
		assert(n && cbd_sdu_ok(out, n) && cbd_rd16(out + 5) == n - 7);
		const uint8_t *total = cbd_find(out, n, 0x10, &len);
		assert(total && len == 2 && cbd_rd16(total) == 6);
		const uint8_t *list = cbd_find(out, n, 0x12, &len);
		assert(list && len && list[0] == (skip < 6 ? 6 - skip : 0));
		uint32_t end = 1;
		for (unsigned i = 0; i < list[0]; i++) {
			assert(end < len);
			end += 1 + list[end] + 4 + 1 + 4;
		}
		assert(end == len);
	}
	uint32_t len = 0;
	n = lookup("unknown/service", 0, out, sizeof(out));
	assert(n == 24 && cbd_sdu_ok(out, n));
	const uint8_t *total = cbd_find(out, n, 0x10, &len);
	assert(total && len == 2 && cbd_rd16(total) == 0 && !cbd_find(out, n, 0x12, &len));
	puts("servreg: audio wire format, buffer limits, paged and empty lookups passed");
	return 0;
}
