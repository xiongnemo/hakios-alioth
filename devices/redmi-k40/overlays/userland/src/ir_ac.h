/*
 * Ported from github.com/iola1999/hackios-xnu-userland (branch k90-port, 3ab7a022), userland/src/apps/ir_ac.h:
 * Copyright (c) 2026 OOSEX GANG, MIT License (its text: irtool.c). The K40 port's changes -- the names of
 * sys/hakios.ir.h and /dev/hakios-ir in place of annibale_ir.h and /dev/annibale-ir, nothing else --
 * Copyright (c) 2026 the HakiOS authors, MIT.
 */
/*
 * Stateful air-conditioner IR protocol encoders for /dev/hakios-ir.
 *
 * Protocols verified directly against raw captures in Flipper-IRDB (CC0-1.0):
 *   - Gree 67-bit (YAW1F/YAP1F and YBOFB): ACs/GREE/Gree_airco.ir, ACs/GREE/GREE_YAPOF.ir,
 *     ACs/Tornado/Tornado_AC_Gree.ir
 *   - Coolix 24-bit (Midea / Hualing / Kelon / Beko / York): ACs/Beko/Beko.ir,
 *     ACs/York/York_full_working.ir, ACs/Ballu/Ballu_R05-BGE.ir,
 *     ACs/Timberk/Timberk_RG05D4-BGE.ir, ACs/Boston_Bay/Boston_Bay_MSAB_09CR.ir,
 *     ACs/Ferroli/Ferroli.ir
 */
#ifndef IR_AC_H
#define IR_AC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hakios.ir.h"

enum ir_ac_proto {
	IR_AC_GREE_YAW1F = 0,   /* Gree YAW1F / YAP1F (byte[5] = 0x40), 16..30 C */
	IR_AC_GREE_YBOFB,       /* Gree YBOFB generic (byte[5] = 0x00), 16..30 C */
	IR_AC_COOLIX,           /* Coolix 24-bit (Midea / Hualing / Kelon), 17..30 C */
};

enum ir_ac_mode {
	IR_AC_COOL = 0,
	IR_AC_HEAT,
	IR_AC_DRY,
	IR_AC_FAN,
	IR_AC_AUTO,
	IR_AC_MODES
};

enum ir_ac_fan {
	IR_AC_FAN_AUTO = 0,
	IR_AC_FAN_LOW,
	IR_AC_FAN_MED,
	IR_AC_FAN_HIGH,
	IR_AC_FANS
};

struct ir_ac_state {
	bool power;
	enum ir_ac_mode mode;
	uint8_t temp_c;         /* 16..30 C (Coolix clamps to 17..30 C) */
	enum ir_ac_fan fan;
	bool swing;
};

static inline uint8_t
ir_ac_min_temp(enum ir_ac_proto proto)
{
	return proto == IR_AC_COOLIX ? 17u : 16u;
}

static inline uint8_t
ir_ac_max_temp(enum ir_ac_proto proto)
{
	(void)proto;
	return 30u;
}

static inline uint8_t
ir_ac_clamp_temp(enum ir_ac_proto proto, uint8_t temp_c)
{
	uint8_t lo = ir_ac_min_temp(proto);
	uint8_t hi = ir_ac_max_temp(proto);

	if (temp_c < lo) {
		return lo;
	}
	if (temp_c > hi) {
		return hi;
	}
	return temp_c;
}

/*
 * Gree 67-bit protocol (38 kHz):
 *   Header 9000 / 4500 us
 *   Bytes 0..3 LSB first + 3 fixed trailer bits (0, 1, 0 = 0x02)
 *   Separator mark 620 us + space 20000 us
 *   Bytes 4..7 LSB first + stop mark 620 us + trailing space 20000 us
 *   Total: 140 timings (<= 512), ~154 ms (<= 600 ms).
 */
static inline void
ir_ac_gree_bytes(uint8_t b[8], const struct ir_ac_state *st, bool yaw1f)
{
	static const uint8_t mode_map[IR_AC_MODES] = {
		[IR_AC_COOL] = 1,
		[IR_AC_HEAT] = 4,
		[IR_AC_DRY]  = 2,
		[IR_AC_FAN]  = 3,
		[IR_AC_AUTO] = 0,
	};
	static const uint8_t fan_map[IR_AC_FANS] = {
		[IR_AC_FAN_AUTO] = 0,
		[IR_AC_FAN_LOW]  = 1,
		[IR_AC_FAN_MED]  = 2,
		[IR_AC_FAN_HIGH] = 3,
	};
	uint8_t mode = st->mode < IR_AC_MODES ? mode_map[st->mode] : 1u;
	uint8_t fan = st->fan < IR_AC_FANS ? fan_map[st->fan] : 0u;
	uint8_t temp = ir_ac_clamp_temp(IR_AC_GREE_YAW1F, st->temp_c);
	uint8_t cksum;

	b[0] = (uint8_t)(mode | (st->power ? 0x08u : 0x00u) | (fan << 4) | (st->swing ? 0x40u : 0x00u));
	b[1] = (uint8_t)(temp - 16u);
	b[2] = 0x20u;                           /* display light enabled */
	b[3] = 0x50u;                           /* fixed protocol signature nibble 0b0101 */
	b[4] = st->swing ? 0x01u : 0x00u;       /* vertical auto-swing */
	b[5] = yaw1f ? 0x40u : 0x00u;           /* YAW1F/YAP1F vs YBOFB flag */
	b[6] = 0x00u;
	cksum = (uint8_t)(((b[0] & 0x0fu) + (b[1] & 0x0fu) + (b[2] & 0x0fu) + (b[3] & 0x0fu) +
	    (b[4] >> 4) + (b[5] >> 4) + (b[6] >> 4) + 10u) & 0x0fu);
	b[7] = (uint8_t)(cksum << 4);
}

static inline void
ir_ac_gree(struct hakios_ir_frame *out, const struct ir_ac_state *st, bool yaw1f)
{
	uint8_t b[8];
	uint32_t *t = out->times_us;

	ir_ac_gree_bytes(b, st, yaw1f);
	memset(out, 0, sizeof(*out));
	out->carrier_hz = 38000;
	*t++ = 9000;
	*t++ = 4500;
	for (unsigned i = 0; i < 32; i++) {
		*t++ = 620;
		*t++ = ((b[i / 8] >> (i % 8)) & 1u) ? 1650u : 580u;
	}
	/* 3 fixed footer bits of first half: 0, 1, 0 */
	*t++ = 620; *t++ = 580;
	*t++ = 620; *t++ = 1650;
	*t++ = 620; *t++ = 580;
	/* Inter-half separator */
	*t++ = 620;
	*t++ = 20000;
	for (unsigned i = 0; i < 32; i++) {
		*t++ = 620;
		*t++ = ((b[4 + i / 8] >> (i % 8)) & 1u) ? 1650u : 580u;
	}
	*t++ = 620;
	*t++ = 20000;
	out->count = (uint32_t)(t - out->times_us);
}

/*
 * Coolix 24-bit protocol (38 kHz, used by Midea / Hualing / Kelon / Beko / York):
 *   24-bit word (B0 << 16 | B1 << 8 | B2) sent as 6 bytes MSB-first: B0, ~B0, B1, ~B1, B2, ~B2.
 *   Sent twice with 4400/4400 header, 560 us mark, 560/1600 us spaces, 5200 us inter-frame gap.
 *   Total: 200 timings (<= 512), ~198 ms (<= 600 ms).
 */
static inline uint32_t
ir_ac_coolix_code(const struct ir_ac_state *st, bool swing_toggle)
{
	/* Temperature 17..30 C Gray-like nibble table verified against Flipper-IRDB captures. */
	static const uint8_t temp_map[14] = {
		0x0, 0x1, 0x3, 0x2, 0x6, 0x7, 0x5, 0x4, 0xc, 0xd, 0x9, 0x8, 0xa, 0xb,
	};
	static const uint8_t fan_map[IR_AC_FANS] = {
		[IR_AC_FAN_AUTO] = 0xbfu,
		[IR_AC_FAN_LOW]  = 0x9fu,
		[IR_AC_FAN_MED]  = 0x5fu,
		[IR_AC_FAN_HIGH] = 0x3fu,
	};
	uint8_t temp;
	uint8_t t_nib;
	uint8_t b1;
	uint8_t b2;

	if (swing_toggle) {
		return 0xb26be0u;
	}
	if (!st->power) {
		return 0xb27be0u;
	}
	temp = ir_ac_clamp_temp(IR_AC_COOLIX, st->temp_c);
	t_nib = temp_map[temp - 17u];
	b1 = st->fan < IR_AC_FANS ? fan_map[st->fan] : 0xbfu;

	switch (st->mode) {
	case IR_AC_COOL:
		b2 = (uint8_t)((t_nib << 4) | 0x00u);
		break;
	case IR_AC_DRY:
		b1 = 0x1fu;                     /* Dry requires Fan Auto0 (0x1f) */
		b2 = (uint8_t)((t_nib << 4) | 0x04u);
		break;
	case IR_AC_AUTO:
		b1 = 0x1fu;                     /* Auto requires Fan Auto0 (0x1f) */
		b2 = (uint8_t)((t_nib << 4) | 0x08u);
		break;
	case IR_AC_HEAT:
		b2 = (uint8_t)((t_nib << 4) | 0x0cu);
		break;
	case IR_AC_FAN:
		b2 = 0xe4u;                     /* Fan-only: temp nibble 0xe ("off"), mode 0b01 */
		break;
	default:
		b2 = (uint8_t)((t_nib << 4) | 0x00u);
		break;
	}
	return 0xb20000u | ((uint32_t)b1 << 8) | (uint32_t)b2;
}

static inline void
ir_ac_coolix_raw(struct hakios_ir_frame *out, uint32_t code24)
{
	uint8_t b0 = (uint8_t)((code24 >> 16) & 0xffu);
	uint8_t b1 = (uint8_t)((code24 >> 8) & 0xffu);
	uint8_t b2 = (uint8_t)(code24 & 0xffu);
	const uint8_t bytes[6] = { b0, (uint8_t)~b0, b1, (uint8_t)~b1, b2, (uint8_t)~b2 };
	uint32_t *t = out->times_us;

	memset(out, 0, sizeof(*out));
	out->carrier_hz = 38000;
	for (unsigned rep = 0; rep < 2; rep++) {
		*t++ = 4400;
		*t++ = 4400;
		for (unsigned idx = 0; idx < 6; idx++) {
			for (int bit = 7; bit >= 0; bit--) {
				*t++ = 560;
				*t++ = ((bytes[idx] >> bit) & 1u) ? 1600u : 560u;
			}
		}
		*t++ = 560;
		*t++ = rep == 0 ? 5200u : 20000u;
	}
	out->count = (uint32_t)(t - out->times_us);
}

static inline void
ir_ac_frame(struct hakios_ir_frame *out, enum ir_ac_proto proto, const struct ir_ac_state *st, bool swing_toggle)
{
	switch (proto) {
	case IR_AC_GREE_YAW1F:
		ir_ac_gree(out, st, true);
		break;
	case IR_AC_GREE_YBOFB:
		ir_ac_gree(out, st, false);
		break;
	case IR_AC_COOLIX:
		ir_ac_coolix_raw(out, ir_ac_coolix_code(st, swing_toggle));
		break;
	}
}

#endif /* IR_AC_H */
