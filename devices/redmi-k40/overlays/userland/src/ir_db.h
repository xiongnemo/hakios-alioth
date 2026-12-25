/*
 * Ported from github.com/iola1999/hackios-xnu-userland (branch k90-port, 3ab7a022), userland/src/apps/ir_db.h:
 * Copyright (c) 2026 OOSEX GANG, MIT License (its text: irtool.c). The K40 port's changes -- the names of
 * sys/hakios.ir.h and /dev/hakios-ir in place of annibale_ir.h and /dev/annibale-ir, nothing else --
 * Copyright (c) 2026 the HakiOS authors, MIT.
 *
 * The codes cited "irext ri=<id>" come from irext/database: Copyright (c) 2019 IRext, MIT License (the same
 * permission notice as in irtool.c). Those cited by a Flipper-IRDB path are CC0-1.0 (Lucaslhm/Flipper-IRDB).
 */
/*
 * Verified IR device catalog for AnnibaleRemote and irtool.
 *
 * Every preset is sourced from permissive public repositories:
 *   - irext/database (MIT License, irext_db_20260929_sqlite3.db), cited as irext ri=<id>
 *   - Lucaslhm/Flipper-IRDB (CC0-1.0 Public Domain), cited by relative .ir path
 *
 * Existing Xiaomi TV and China Mobile set-top box (sets 1..8) tables match ir_codes.h exactly.
 */
#ifndef IR_DB_H
#define IR_DB_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ir_ac.h"
#include "ir_codes.h"

enum ir_category {
	IR_CAT_TV = 0,
	IR_CAT_STB,
	IR_CAT_AC,
	IR_CAT_FAN,
	IR_CAT_AV,
	IR_CATEGORIES
};

static const char *const ir_category_names[IR_CATEGORIES] = {
	"电视",
	"机顶盒",
	"空调",
	"风扇",
	"投影与音响",
};

static const char *const ir_category_ids[IR_CATEGORIES] = {
	"tv",
	"stb",
	"ac",
	"fan",
	"av",
};

/*
 * Encoded key entry in ir_preset.codes[]:
 *   0 = unsupported
 *   IR_K(cmd)                = use preset default proto and address
 *   IR_KA(proto, addr, cmd)  = override proto and address for this key
 */
#define IR_KEY_VALID            0x80000000u
#define IR_KEY_OVERRIDE         0x40000000u
#define IR_K(cmd)               (IR_KEY_VALID | ((uint32_t)(cmd) & 0xffu))
#define IR_KA(proto, addr, cmd) (IR_KEY_VALID | IR_KEY_OVERRIDE | (((uint32_t)(proto) & 0x0fu) << 24) | \
	    (((uint32_t)(addr) & 0xffffu) << 8) | ((uint32_t)(cmd) & 0xffu))

struct ir_preset {
	const char *label;      /* Short scheme label shown in preset switcher */
	enum ir_proto proto;
	uint16_t address;       /* NEC/NECx: (b0 << 8 | b1); MiTV/SIRC/RC5: protocol address */
	uint32_t codes[IR_KEYS];
};

struct ir_ac_preset {
	const char *label;
	enum ir_ac_proto proto;
};

struct ir_brand {
	const char *id;         /* Stable ID for NSUserDefaults and irtool CLI */
	const char *title;      /* Display title (Simplified Chinese) */
	const char *subtitle;   /* Short brand/alias hint in device picker */
	enum ir_category category;
	bool is_ac;
	uint16_t preset_offset;
	uint8_t preset_count;
};

#define IR_CMCC_ARROWS \
	[IR_POWER] = IR_K(0xdc), [IR_UP] = IR_K(0xca), [IR_DOWN] = IR_K(0xd2), [IR_LEFT] = IR_K(0x99), \
	[IR_RIGHT] = IR_K(0xc1), [IR_OK] = IR_K(0xce), [IR_VOLUME_UP] = IR_K(0x80), [IR_VOLUME_DOWN] = IR_K(0x81)
#define IR_CMCC_FEW \
	[IR_POWER] = IR_K(0xdc), [IR_UP] = IR_K(0xca), [IR_OK] = IR_K(0xce)

static const struct ir_preset ir_presets[] = {
	/* ==== TV (indices 0..14) ==== */

	/* [0] Xiaomi / Redmi TV — exact legacy ir_tv_codes (irext ri=10913 + Flipper-IRDB TVs/Xiaomi/Xiaomi_TV.ir) */
	{ "标准", IR_PROTO_MITV, 0x0086, {
		[IR_POWER] = IR_KA(IR_PROTO_MITV, 0x003c, 0xcc),
		[IR_UP] = IR_K(0x05), [IR_DOWN] = IR_K(0x06), [IR_LEFT] = IR_K(0x0b), [IR_RIGHT] = IR_K(0x0c),
		[IR_OK] = IR_K(0x0d), [IR_BACK] = IR_K(0x07), [IR_HOME] = IR_K(0x08), [IR_MENU] = IR_K(0x04),
		[IR_VOLUME_UP] = IR_K(0x0e), [IR_VOLUME_DOWN] = IR_K(0x0f), [IR_MUTE] = IR_K(0xa1),
		[IR_SOURCE] = IR_K(0x01), [IR_SETTINGS] = IR_K(0xa4),
		[IR_0] = IR_K(0xca), [IR_1] = IR_K(0xc1), [IR_2] = IR_K(0xc2), [IR_3] = IR_K(0xc3), [IR_4] = IR_K(0xc4),
		[IR_5] = IR_K(0xc5), [IR_6] = IR_K(0xc6), [IR_7] = IR_K(0xc7), [IR_8] = IR_K(0xc8), [IR_9] = IR_K(0xc9),
	} },

	/* [1] Hisense TV #1 — NEC 00 BF (irext ri=13139 MIT + Flipper-IRDB TVs/Hisense/Hisense_32A4HAU.ir CC0) */
	{ "方案 1", IR_PROTO_NEC, 0x00bf, {
		[IR_POWER] = IR_K(0x0d), [IR_UP] = IR_K(0x16), [IR_DOWN] = IR_K(0x17), [IR_LEFT] = IR_K(0x19),
		[IR_RIGHT] = IR_K(0x18), [IR_OK] = IR_K(0x15), [IR_BACK] = IR_K(0x48), [IR_HOME] = IR_K(0x94),
		[IR_MENU] = IR_K(0x14), [IR_VOLUME_UP] = IR_K(0x44), [IR_VOLUME_DOWN] = IR_K(0x43),
		[IR_MUTE] = IR_K(0x0e), [IR_SOURCE] = IR_K(0x12), [IR_SETTINGS] = IR_K(0x98),
		[IR_CHANNEL_UP] = IR_K(0x4a), [IR_CHANNEL_DOWN] = IR_K(0x4b),
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },
	/* [2] Hisense TV #2 — NEC 04 FB (Flipper-IRDB TVs/Hisense/Hisense_55U6K.ir CC0) */
	{ "方案 2", IR_PROTO_NEC, 0x04fb, {
		[IR_POWER] = IR_K(0x08), [IR_UP] = IR_K(0x56), [IR_DOWN] = IR_K(0x57), [IR_LEFT] = IR_K(0x58),
		[IR_RIGHT] = IR_K(0x59), [IR_OK] = IR_K(0x5a), [IR_BACK] = IR_K(0x04), [IR_HOME] = IR_K(0x4a),
		[IR_MENU] = IR_K(0x43), [IR_VOLUME_UP] = IR_K(0x02), [IR_VOLUME_DOWN] = IR_K(0x03),
		[IR_MUTE] = IR_K(0x09), [IR_SOURCE] = IR_K(0x0b), [IR_SETTINGS] = IR_K(0xe4),
		[IR_CHANNEL_UP] = IR_K(0x00), [IR_CHANNEL_DOWN] = IR_K(0x01),
	} },

	/* [3] Skyworth TV #1 — NEC 00 BD (irext ri=13111 MIT) */
	{ "方案 1", IR_PROTO_NEC, 0x00bd, {
		[IR_POWER] = IR_K(0x01), [IR_UP] = IR_K(0x0b), [IR_DOWN] = IR_K(0x0f), [IR_LEFT] = IR_K(0x49),
		[IR_RIGHT] = IR_K(0x4a), [IR_OK] = IR_K(0x0d), [IR_BACK] = IR_K(0x54), [IR_HOME] = IR_K(0x0a),
		[IR_MENU] = IR_K(0x0a), [IR_VOLUME_UP] = IR_K(0x0c), [IR_VOLUME_DOWN] = IR_K(0x10),
		[IR_MUTE] = IR_K(0x04), [IR_SOURCE] = IR_K(0x08),
		[IR_0] = IR_K(0x41), [IR_1] = IR_K(0x15), [IR_2] = IR_K(0x16), [IR_3] = IR_K(0x17), [IR_4] = IR_K(0x19),
		[IR_5] = IR_K(0x1a), [IR_6] = IR_K(0x1b), [IR_7] = IR_K(0x1d), [IR_8] = IR_K(0x1e), [IR_9] = IR_K(0x1f),
	} },
	/* [4] Skyworth TV #2 — NECx/TC9012 0E 0E (irext ri=13278 MIT) */
	{ "方案 2", IR_PROTO_NECX, 0x0e0e, {
		[IR_POWER] = IR_K(0x0c), [IR_UP] = IR_K(0x42), [IR_DOWN] = IR_K(0x43), [IR_LEFT] = IR_K(0x44),
		[IR_RIGHT] = IR_K(0x45), [IR_OK] = IR_K(0x46), [IR_MENU] = IR_K(0x11),
		[IR_VOLUME_UP] = IR_K(0x15), [IR_VOLUME_DOWN] = IR_K(0x16), [IR_MUTE] = IR_K(0x0d),
		[IR_SOURCE] = IR_K(0x0f),
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },

	/* [5] TCL TV #1 — NEC 40 40 (irext ri=13220 MIT) */
	{ "方案 1", IR_PROTO_NEC, 0x4040, {
		[IR_POWER] = IR_K(0x0a), [IR_UP] = IR_K(0x0b), [IR_DOWN] = IR_K(0x0e), [IR_LEFT] = IR_K(0x10),
		[IR_RIGHT] = IR_K(0x11), [IR_OK] = IR_K(0x0d), [IR_BACK] = IR_K(0x18), [IR_HOME] = IR_K(0x40),
		[IR_MENU] = IR_K(0x40), [IR_VOLUME_UP] = IR_K(0x15), [IR_VOLUME_DOWN] = IR_K(0x1c),
		[IR_MUTE] = IR_K(0x0f), [IR_SOURCE] = IR_K(0x41),
		[IR_0] = IR_K(0x45), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },
	/* [6] TCL TV #2 — NEC EA C7 (Flipper-IRDB TVs/TCL/TCL_32S327.ir CC0) */
	{ "方案 2", IR_PROTO_NEC, 0xeac7, {
		[IR_POWER] = IR_K(0x17), [IR_UP] = IR_K(0x19), [IR_DOWN] = IR_K(0x33), [IR_LEFT] = IR_K(0x1e),
		[IR_RIGHT] = IR_K(0x2d), [IR_OK] = IR_K(0x2a), [IR_BACK] = IR_K(0x66), [IR_HOME] = IR_K(0x03),
		[IR_VOLUME_UP] = IR_K(0x0f), [IR_VOLUME_DOWN] = IR_K(0x10),
	} },

	/* [7] Sony TV — SIRC 12/15-bit 40 kHz (irext ri=1626 MIT + Flipper-IRDB TVs/Sony/Sony_Bravia_KDL-46W905A.ir CC0) */
	{ "标准", IR_PROTO_SIRC12, 0x0001, {
		[IR_POWER] = IR_K(0x15), [IR_UP] = IR_K(0x74), [IR_DOWN] = IR_K(0x75), [IR_LEFT] = IR_K(0x34),
		[IR_RIGHT] = IR_K(0x33), [IR_OK] = IR_K(0x65),
		[IR_BACK] = IR_KA(IR_PROTO_SIRC15, 0x0097, 0x23),
		[IR_HOME] = IR_K(0x60), [IR_MENU] = IR_K(0x60),
		[IR_VOLUME_UP] = IR_K(0x12), [IR_VOLUME_DOWN] = IR_K(0x13), [IR_MUTE] = IR_K(0x14),
		[IR_SOURCE] = IR_K(0x25), [IR_CHANNEL_UP] = IR_K(0x10), [IR_CHANNEL_DOWN] = IR_K(0x11),
		[IR_0] = IR_K(0x09), [IR_1] = IR_K(0x00), [IR_2] = IR_K(0x01), [IR_3] = IR_K(0x02), [IR_4] = IR_K(0x03),
		[IR_5] = IR_K(0x04), [IR_6] = IR_K(0x05), [IR_7] = IR_K(0x06), [IR_8] = IR_K(0x07), [IR_9] = IR_K(0x08),
	} },

	/* [8] Samsung TV — Samsung32 07 07 (irext ri=1608 MIT + Flipper-IRDB TVs/Samsung/Samsung.ir & AA59-00484A.ir CC0) */
	{ "标准", IR_PROTO_NECX, 0x0707, {
		[IR_POWER] = IR_K(0x02), [IR_UP] = IR_K(0x60), [IR_DOWN] = IR_K(0x61), [IR_LEFT] = IR_K(0x65),
		[IR_RIGHT] = IR_K(0x62), [IR_OK] = IR_K(0x68), [IR_BACK] = IR_K(0x58), [IR_HOME] = IR_K(0x79),
		[IR_MENU] = IR_K(0x1a), [IR_VOLUME_UP] = IR_K(0x07), [IR_VOLUME_DOWN] = IR_K(0x0b),
		[IR_MUTE] = IR_K(0x0f), [IR_SOURCE] = IR_K(0x01),
		[IR_CHANNEL_UP] = IR_K(0x12), [IR_CHANNEL_DOWN] = IR_K(0x10),
		[IR_0] = IR_K(0x11), [IR_1] = IR_K(0x04), [IR_2] = IR_K(0x05), [IR_3] = IR_K(0x06), [IR_4] = IR_K(0x08),
		[IR_5] = IR_K(0x09), [IR_6] = IR_K(0x0a), [IR_7] = IR_K(0x0c), [IR_8] = IR_K(0x0d), [IR_9] = IR_K(0x0e),
	} },

	/* [9] LG TV — NEC 04 FB (irext ri=13238 MIT + Flipper-IRDB TVs/LG/LG_32LF650V.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0x04fb, {
		[IR_POWER] = IR_K(0x08), [IR_UP] = IR_K(0x40), [IR_DOWN] = IR_K(0x41), [IR_LEFT] = IR_K(0x07),
		[IR_RIGHT] = IR_K(0x06), [IR_OK] = IR_K(0x44), [IR_BACK] = IR_K(0x28), [IR_HOME] = IR_K(0x7c),
		[IR_MENU] = IR_K(0x43), [IR_VOLUME_UP] = IR_K(0x02), [IR_VOLUME_DOWN] = IR_K(0x03),
		[IR_MUTE] = IR_K(0x09), [IR_SOURCE] = IR_K(0x0b),
		[IR_CHANNEL_UP] = IR_K(0x00), [IR_CHANNEL_DOWN] = IR_K(0x01),
		[IR_0] = IR_K(0x10), [IR_1] = IR_K(0x11), [IR_2] = IR_K(0x12), [IR_3] = IR_K(0x13), [IR_4] = IR_K(0x14),
		[IR_5] = IR_K(0x15), [IR_6] = IR_K(0x16), [IR_7] = IR_K(0x17), [IR_8] = IR_K(0x18), [IR_9] = IR_K(0x19),
	} },

	/* [10] Changhong TV — NEC 40 BF (irext ri=13187 MIT) */
	{ "标准", IR_PROTO_NEC, 0x40bf, {
		[IR_POWER] = IR_K(0x12), [IR_UP] = IR_K(0x19), [IR_DOWN] = IR_K(0x1d), [IR_LEFT] = IR_K(0x46),
		[IR_RIGHT] = IR_K(0x47), [IR_OK] = IR_K(0x0a), [IR_BACK] = IR_K(0x40), [IR_HOME] = IR_K(0x51),
		[IR_MENU] = IR_K(0x5b), [IR_VOLUME_UP] = IR_K(0x1a), [IR_VOLUME_DOWN] = IR_K(0x1e),
		[IR_MUTE] = IR_K(0x10), [IR_SOURCE] = IR_K(0x14), [IR_SETTINGS] = IR_K(0x49),
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },

	/* [11] Haier TV #1 — NECx/TC9012 18 18 (irext ri=13280 MIT) */
	{ "方案 1", IR_PROTO_NECX, 0x1818, {
		[IR_POWER] = IR_K(0x0b), [IR_UP] = IR_K(0x64), [IR_DOWN] = IR_K(0x66), [IR_LEFT] = IR_K(0x65),
		[IR_RIGHT] = IR_K(0x67), [IR_OK] = IR_K(0x68), [IR_BACK] = IR_K(0x69), [IR_HOME] = IR_K(0xab),
		[IR_MENU] = IR_K(0x1c), [IR_VOLUME_UP] = IR_K(0x1b), [IR_VOLUME_DOWN] = IR_K(0x1a),
		[IR_MUTE] = IR_K(0x0c), [IR_SOURCE] = IR_K(0x15),
		[IR_0] = IR_K(0x09), [IR_1] = IR_K(0x00), [IR_2] = IR_K(0x01), [IR_3] = IR_K(0x02), [IR_4] = IR_K(0x03),
		[IR_5] = IR_K(0x04), [IR_6] = IR_K(0x05), [IR_7] = IR_K(0x06), [IR_8] = IR_K(0x07), [IR_9] = IR_K(0x08),
	} },
	/* [12] Haier TV #2 — NEC 00 7B (irext ri=13247 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0x007b, {
		[IR_POWER] = IR_K(0x02), [IR_UP] = IR_K(0x0c), [IR_DOWN] = IR_K(0x0d), [IR_LEFT] = IR_K(0x10),
		[IR_RIGHT] = IR_K(0x12), [IR_OK] = IR_K(0x11), [IR_BACK] = IR_K(0x15), [IR_MENU] = IR_K(0x11),
		[IR_VOLUME_UP] = IR_K(0x12), [IR_VOLUME_DOWN] = IR_K(0x10), [IR_MUTE] = IR_K(0x56),
		[IR_SOURCE] = IR_K(0x09),
		[IR_0] = IR_K(0x55), [IR_1] = IR_K(0x48), [IR_2] = IR_K(0x49), [IR_3] = IR_K(0x4a), [IR_4] = IR_K(0x4c),
		[IR_5] = IR_K(0x4d), [IR_6] = IR_K(0x4e), [IR_7] = IR_K(0x50), [IR_8] = IR_K(0x51), [IR_9] = IR_K(0x52),
	} },

	/* [13] Philips TV #1 — RC5/RC5X 00 36 kHz (Flipper-IRDB TVs/Philips/Philips_14PT136B00.ir CC0) */
	{ "RC5", IR_PROTO_RC5, 0x0000, {
		[IR_POWER] = IR_K(0x0c), [IR_MUTE] = IR_K(0x0d),
		[IR_VOLUME_UP] = IR_K(0x10), [IR_VOLUME_DOWN] = IR_K(0x11),
		[IR_CHANNEL_UP] = IR_K(0x20), [IR_CHANNEL_DOWN] = IR_K(0x21),
		[IR_MENU] = IR_K(0x52),         /* RC5X 0x12 => bit 6 set (0x52) */
		[IR_SETTINGS] = IR_K(0x7a),     /* RC5X 0x3a => bit 6 set (0x7a) */
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },
	/* [14] Philips TV #2 — NEC 40 BF (irext ri=13437 MIT) */
	{ "NEC", IR_PROTO_NEC, 0x40bf, {
		[IR_POWER] = IR_K(0x12), [IR_UP] = IR_K(0x1b), [IR_DOWN] = IR_K(0x1f), [IR_LEFT] = IR_K(0x1e),
		[IR_RIGHT] = IR_K(0x1a), [IR_OK] = IR_K(0x0a), [IR_BACK] = IR_K(0x4d), [IR_MENU] = IR_K(0x5b),
		[IR_VOLUME_UP] = IR_K(0x1a), [IR_VOLUME_DOWN] = IR_K(0x1e), [IR_MUTE] = IR_K(0x10),
		[IR_SOURCE] = IR_K(0x14),
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },

	/* ==== Set-Top Boxes (indices 15..28) ==== */

	/* [15..22] China Mobile Box sets 1..8 — exact legacy ir_boxes (irext ri=13054..13057 MIT) */
	{ "1", IR_PROTO_NEC, 0x22dd, {
		IR_CMCC_ARROWS,
		[IR_BACK] = IR_K(0x95), [IR_MENU] = IR_K(0x82), [IR_HOME] = IR_K(0x88),
		[IR_MUTE] = IR_K(0x9c), [IR_SETTINGS] = IR_K(0x8d),
		[IR_CHANNEL_UP] = IR_K(0x85), [IR_CHANNEL_DOWN] = IR_K(0x86),
		[IR_0] = IR_K(0x87), [IR_1] = IR_K(0x92), [IR_2] = IR_K(0x93), [IR_3] = IR_K(0xcc), [IR_4] = IR_K(0x8e),
		[IR_5] = IR_K(0x8f), [IR_6] = IR_K(0xc8), [IR_7] = IR_K(0x8a), [IR_8] = IR_K(0x8b), [IR_9] = IR_K(0xc4),
	} },
	{ "2", IR_PROTO_NEC, 0xb34c, { IR_CMCC_ARROWS, [IR_BACK] = IR_K(0xc5), [IR_MENU] = IR_K(0x82), [IR_HOME] = IR_K(0x88) } },
	{ "3", IR_PROTO_NEC, 0xb24d, { IR_CMCC_ARROWS, [IR_BACK] = IR_K(0xc5), [IR_MENU] = IR_K(0x88) } },
	{ "4", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0x18), [IR_UP] = IR_K(0x46), [IR_DOWN] = IR_K(0x16), [IR_LEFT] = IR_K(0x47),
		[IR_RIGHT] = IR_K(0x15), [IR_OK] = IR_K(0x55), [IR_BACK] = IR_K(0x40), [IR_MENU] = IR_K(0x04),
		[IR_HOME] = IR_K(0x4e), [IR_VOLUME_UP] = IR_K(0x14), [IR_VOLUME_DOWN] = IR_K(0x10),
	} },
	{ "5", IR_PROTO_NEC, 0x01fd, { IR_CMCC_FEW } },
	{ "6", IR_PROTO_NEC, 0x00ff, { IR_CMCC_FEW } },
	{ "7", IR_PROTO_NEC, 0xb14e, { IR_CMCC_FEW } },
	{ "8", IR_PROTO_NEC, 0x3bc4, { IR_CMCC_FEW } },

	/* [23] Xiaomi MiBox — MiTV (irext ri=4293 MIT + Flipper-IRDB Streaming_Devices/Xiaomi/Xiaomi_MiBox1.ir CC0) */
	{ "标准", IR_PROTO_MITV, 0x0086, {
		[IR_POWER] = IR_KA(IR_PROTO_MITV, 0x003c, 0xcc),
		[IR_UP] = IR_K(0x05), [IR_DOWN] = IR_K(0x06), [IR_LEFT] = IR_K(0x0b), [IR_RIGHT] = IR_K(0x0c),
		[IR_OK] = IR_K(0x0d), [IR_BACK] = IR_K(0x07), [IR_HOME] = IR_K(0x08), [IR_MENU] = IR_K(0x04),
		[IR_VOLUME_UP] = IR_K(0x0e), [IR_VOLUME_DOWN] = IR_K(0x0f),
	} },

	/* [24] China Telecom IPTV #1 — NEC 02 FD (irext ri=8622 MIT) */
	{ "方案 1", IR_PROTO_NEC, 0x02fd, {
		[IR_POWER] = IR_K(0x14), [IR_UP] = IR_K(0x12), [IR_DOWN] = IR_K(0x13), [IR_LEFT] = IR_K(0x11),
		[IR_RIGHT] = IR_K(0x10), [IR_OK] = IR_K(0x15), [IR_BACK] = IR_K(0x19), [IR_MENU] = IR_K(0x1b),
		[IR_VOLUME_UP] = IR_K(0x40), [IR_VOLUME_DOWN] = IR_K(0x48), [IR_MUTE] = IR_K(0x18),
		[IR_CHANNEL_UP] = IR_K(0x44), [IR_CHANNEL_DOWN] = IR_K(0x4c),
		[IR_0] = IR_K(0x0a), [IR_1] = IR_K(0x00), [IR_2] = IR_K(0x01), [IR_3] = IR_K(0x02), [IR_4] = IR_K(0x03),
		[IR_5] = IR_K(0x04), [IR_6] = IR_K(0x05), [IR_7] = IR_K(0x06), [IR_8] = IR_K(0x07), [IR_9] = IR_K(0x09),
	} },
	/* [25] China Telecom IPTV #2 — NEC 10 EF (irext ri=8623 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0x10ef, {
		[IR_POWER] = IR_K(0x5f), [IR_UP] = IR_K(0x50), [IR_DOWN] = IR_K(0x45), [IR_LEFT] = IR_K(0x51),
		[IR_RIGHT] = IR_K(0x12), [IR_OK] = IR_K(0x13), [IR_MENU] = IR_K(0x44),
		[IR_VOLUME_UP] = IR_K(0x12), [IR_VOLUME_DOWN] = IR_K(0x51), [IR_MUTE] = IR_K(0x4f),
		[IR_0] = IR_K(0x0c), [IR_1] = IR_K(0x0f), [IR_2] = IR_K(0x0e), [IR_3] = IR_K(0x0d), [IR_4] = IR_K(0x0b),
		[IR_5] = IR_K(0x16), [IR_6] = IR_K(0x1f), [IR_7] = IR_K(0x54), [IR_8] = IR_K(0x4b), [IR_9] = IR_K(0x53),
	} },

	/* [26] Huawei IPTV — NEC B3 4C (irext ri=8626 MIT) */
	{ "标准", IR_PROTO_NEC, 0xb34c, {
		[IR_POWER] = IR_K(0xdc), [IR_UP] = IR_K(0xca), [IR_DOWN] = IR_K(0xd2), [IR_LEFT] = IR_K(0x99),
		[IR_RIGHT] = IR_K(0xc1), [IR_OK] = IR_K(0xce), [IR_BACK] = IR_K(0xc5), [IR_MENU] = IR_K(0x9a),
		[IR_VOLUME_UP] = IR_K(0x80), [IR_VOLUME_DOWN] = IR_K(0x81), [IR_MUTE] = IR_K(0x9c),
		[IR_CHANNEL_UP] = IR_K(0xdd), [IR_CHANNEL_DOWN] = IR_K(0x8c),
		[IR_0] = IR_K(0x87), [IR_1] = IR_K(0x92), [IR_2] = IR_K(0x93), [IR_3] = IR_K(0xcc), [IR_4] = IR_K(0x8e),
		[IR_5] = IR_K(0x8f), [IR_6] = IR_K(0xc8), [IR_7] = IR_K(0x8a), [IR_8] = IR_K(0x8b), [IR_9] = IR_K(0xc4),
	} },

	/* [27] ZTE IPTV — NEC 00 FF (irext ri=8607 MIT) */
	{ "标准", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0x40), [IR_UP] = IR_K(0x47), [IR_DOWN] = IR_K(0x4b), [IR_LEFT] = IR_K(0x48),
		[IR_RIGHT] = IR_K(0x4a), [IR_OK] = IR_K(0x49), [IR_BACK] = IR_K(0x4c), [IR_MENU] = IR_K(0x4d),
		[IR_VOLUME_UP] = IR_K(0x0c), [IR_VOLUME_DOWN] = IR_K(0x18), [IR_MUTE] = IR_K(0x12),
		[IR_CHANNEL_UP] = IR_K(0x0d), [IR_CHANNEL_DOWN] = IR_K(0x13),
		[IR_0] = IR_K(0x00), [IR_1] = IR_K(0x01), [IR_2] = IR_K(0x02), [IR_3] = IR_K(0x03), [IR_4] = IR_K(0x04),
		[IR_5] = IR_K(0x05), [IR_6] = IR_K(0x06), [IR_7] = IR_K(0x07), [IR_8] = IR_K(0x08), [IR_9] = IR_K(0x09),
	} },

	/* [28] Skyworth IPTV — NEC B3 4C (irext ri=8634 MIT) */
	{ "标准", IR_PROTO_NEC, 0xb34c, {
		[IR_POWER] = IR_K(0xdc), [IR_UP] = IR_K(0xca), [IR_DOWN] = IR_K(0xd2), [IR_LEFT] = IR_K(0x99),
		[IR_RIGHT] = IR_K(0xc1), [IR_OK] = IR_K(0xce), [IR_BACK] = IR_K(0xc5), [IR_MENU] = IR_K(0x88),
		[IR_VOLUME_UP] = IR_K(0x80), [IR_VOLUME_DOWN] = IR_K(0x81), [IR_MUTE] = IR_K(0x94),
		[IR_CHANNEL_UP] = IR_K(0xdd), [IR_CHANNEL_DOWN] = IR_K(0x8c),
		[IR_0] = IR_K(0x87), [IR_1] = IR_K(0x92), [IR_2] = IR_K(0x93), [IR_3] = IR_K(0xcc), [IR_4] = IR_K(0x8e),
		[IR_5] = IR_K(0x8f), [IR_6] = IR_K(0xc8), [IR_7] = IR_K(0x8a), [IR_8] = IR_K(0x8b), [IR_9] = IR_K(0xc4),
	} },

	/* ==== Fans (indices 29..36) ==== */

	/* [29] Midea / Airmate / Pioneer Fan #1 — NEC 01 FE (irext ri=9686, 9669, 9714 MIT) */
	{ "方案 1", IR_PROTO_NEC, 0x01fe, {
		[IR_POWER] = IR_K(0x03), [IR_SPEED] = IR_K(0x07), [IR_SWING] = IR_K(0x13), [IR_MODE] = IR_K(0x0f),
	} },
	/* [30] Midea / Pioneer Fan #2 — NEC 01 FE (irext ri=9689, 9717 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0x01fe, {
		[IR_POWER] = IR_K(0x03), [IR_SPEED] = IR_K(0x43), [IR_SWING] = IR_K(0xc7),
	} },
	/* [31] Pioneer / Kelon / GreatWall Fan #3 — NEC 00 FF (irext ri=9763, 9710 MIT) */
	{ "方案 3", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0x06), [IR_SPEED] = IR_K(0x03), [IR_SWING] = IR_K(0x44),
	} },

	/* [32] Honeywell Fan — NEC 01 FE (Flipper-IRDB Fans/Honeywell/Honeywell_Fan_C152.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0x01fe, {
		[IR_POWER] = IR_K(0x1d), [IR_SPEED] = IR_K(0x1a), [IR_SWING] = IR_K(0x18),
		[IR_MODE] = IR_K(0x08), [IR_TIMER] = IR_K(0x0d),
	} },

	/* [33] Daewoo / Tower Fan #1 — NEC 00 FF (Flipper-IRDB Fans/Daewoo/Daewoo_DDV200.ir CC0) */
	{ "方案 1", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0x45), [IR_SPEED] = IR_K(0x47), [IR_SWING] = IR_K(0x1c),
		[IR_MODE] = IR_K(0x40), [IR_TIMER] = IR_K(0x19),
	} },
	/* [34] Tower Fan #2 — NEC 00 FF (Flipper-IRDB Fans/Silver_Crest/SilverCrest_Fan.ir & UFESA-TW1700 CC0) */
	{ "方案 2", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0x46), [IR_SPEED] = IR_K(0x44), [IR_SWING] = IR_K(0x43),
		[IR_MODE] = IR_K(0x0d), [IR_TIMER] = IR_K(0x16),
	} },

	/* [35] Iris / Woozoo Circulator Fan — NEC 80 DE (Flipper-IRDB Fans/Woozoo/Woozoo_Fan.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0x80de, {
		[IR_POWER] = IR_K(0x00), [IR_SPEED] = IR_K(0x08), [IR_SWING] = IR_K(0x15),
		[IR_MODE] = IR_K(0x09), [IR_TIMER] = IR_K(0x12),
	} },

	/* [36] AUX Fan — NEC 00 FF (irext ri=9770 MIT) */
	{ "标准", IR_PROTO_NEC, 0x00ff, {
		[IR_POWER] = IR_K(0xc4), [IR_SPEED] = IR_K(0xc8), [IR_MODE] = IR_K(0xc9),
	} },

	/* ==== Projectors & Audio (indices 37..49) ==== */

	/* [37] XGIMI Projector #1 — NEC 21 DE (irext ri=12737 MIT) */
	{ "方案 1", IR_PROTO_NEC, 0x21de, {
		[IR_POWER] = IR_K(0x4d), [IR_UP] = IR_K(0x0b), [IR_DOWN] = IR_K(0x0e), [IR_LEFT] = IR_K(0x10),
		[IR_RIGHT] = IR_K(0x11), [IR_OK] = IR_K(0x0d), [IR_BACK] = IR_K(0x42), [IR_HOME] = IR_K(0x1a),
		[IR_MENU] = IR_K(0x47), [IR_VOLUME_UP] = IR_K(0x18), [IR_VOLUME_DOWN] = IR_K(0x17),
	} },
	/* [38] XGIMI Projector #2 — NEC 02 FD (irext ri=12738 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0x02fd, {
		[IR_POWER] = IR_K(0x1d), [IR_UP] = IR_K(0x09), [IR_DOWN] = IR_K(0x01), [IR_LEFT] = IR_K(0x0a),
		[IR_RIGHT] = IR_K(0x08), [IR_OK] = IR_K(0x0b), [IR_BACK] = IR_K(0x4c), [IR_MENU] = IR_K(0x1e),
		[IR_VOLUME_UP] = IR_K(0x11), [IR_VOLUME_DOWN] = IR_K(0x15),
	} },

	/* [39] Epson Projector #1 — NEC 83 55 (Flipper-IRDB Projectors/Epson/Epson.ir CC0) */
	{ "方案 1", IR_PROTO_NEC, 0x8355, {
		[IR_POWER] = IR_K(0x90), [IR_SOURCE] = IR_K(0x73), [IR_UP] = IR_K(0xb0), [IR_DOWN] = IR_K(0xb2),
		[IR_LEFT] = IR_K(0xb3), [IR_RIGHT] = IR_K(0xb1), [IR_OK] = IR_K(0x85), [IR_HOME] = IR_K(0x95),
		[IR_MENU] = IR_K(0x9a), [IR_VOLUME_UP] = IR_K(0x98), [IR_VOLUME_DOWN] = IR_K(0x99),
	} },
	/* [40] Epson Projector #2 — NEC E7 0A (irext ri=13720 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0xe70a, {
		[IR_POWER] = IR_K(0x12), [IR_UP] = IR_K(0x40), [IR_DOWN] = IR_K(0x41), [IR_LEFT] = IR_K(0x42),
		[IR_RIGHT] = IR_K(0x43), [IR_OK] = IR_K(0x13), [IR_BACK] = IR_K(0x1d), [IR_MENU] = IR_K(0x1b),
		[IR_VOLUME_UP] = IR_K(0x43), [IR_VOLUME_DOWN] = IR_K(0x42),
	} },

	/* [41] BenQ Projector #1 — NEC 00 30 (Flipper-IRDB Projectors/BenQ/BenQ_TH671ST.ir CC0) */
	{ "方案 1", IR_PROTO_NEC, 0x0030, {
		[IR_POWER] = IR_K(0x4f), [IR_SOURCE] = IR_K(0x04), [IR_MUTE] = IR_K(0x14),
		[IR_UP] = IR_K(0x0b), [IR_DOWN] = IR_K(0x0c), [IR_LEFT] = IR_K(0x0d), [IR_RIGHT] = IR_K(0x0e),
		[IR_OK] = IR_K(0x15), [IR_BACK] = IR_K(0x85), [IR_MENU] = IR_K(0x0f),
		[IR_VOLUME_UP] = IR_K(0x82), [IR_VOLUME_DOWN] = IR_K(0x83),
	} },
	/* [42] BenQ Projector #2 — NEC 00 30 (irext ri=10014 MIT) */
	{ "方案 2", IR_PROTO_NEC, 0x0030, {
		[IR_POWER] = IR_K(0x02), [IR_UP] = IR_K(0x0b), [IR_DOWN] = IR_K(0x0c), [IR_LEFT] = IR_K(0x0d),
		[IR_RIGHT] = IR_K(0x0e), [IR_OK] = IR_K(0x10), [IR_BACK] = IR_K(0x0f), [IR_MENU] = IR_K(0x0f),
		[IR_VOLUME_UP] = IR_K(0x82), [IR_VOLUME_DOWN] = IR_K(0x83),
	} },

	/* [43] JMGO Projector — NEC 80 19 (irext ri=9998 MIT) */
	{ "标准", IR_PROTO_NEC, 0x8019, {
		[IR_POWER] = IR_K(0x10), [IR_UP] = IR_K(0x17), [IR_DOWN] = IR_K(0x16), [IR_LEFT] = IR_K(0x4f),
		[IR_RIGHT] = IR_K(0x51), [IR_OK] = IR_K(0x50), [IR_BACK] = IR_K(0x1a), [IR_MENU] = IR_K(0x18),
		[IR_VOLUME_UP] = IR_K(0x1c), [IR_VOLUME_DOWN] = IR_K(0x46),
	} },

	/* [44] Sony Audio / Soundbar — SIRC15 40 kHz (Flipper-IRDB Sony_Amp.ir & Sony_Soundbar_HT-XT3.ir CC0 + irext ri=11182 MIT) */
	{ "标准", IR_PROTO_SIRC15, 0x0030, {
		[IR_POWER] = IR_K(0x15), [IR_VOLUME_UP] = IR_K(0x12), [IR_VOLUME_DOWN] = IR_K(0x13),
		[IR_MUTE] = IR_K(0x14), [IR_SOURCE] = IR_KA(IR_PROTO_SIRC15, 0x00b0, 0x69),
	} },

	/* [45] JBL Soundbar #1 — NEC 02 BD (Flipper-IRDB SoundBars/JBL/JBL_CINEMA_SB120.ir CC0) */
	{ "SB120", IR_PROTO_NEC, 0x02bd, {
		[IR_POWER] = IR_K(0x53), [IR_MUTE] = IR_K(0xad), [IR_SOURCE] = IR_K(0x6d),
		[IR_VOLUME_UP] = IR_K(0x26), [IR_VOLUME_DOWN] = IR_K(0x28),
		[IR_OK] = IR_K(0x0d), [IR_LEFT] = IR_K(0x25), [IR_RIGHT] = IR_K(0x27),
	} },
	/* [46] JBL Soundbar #2 — NEC 86 FF (Flipper-IRDB SoundBars/JBL/JBL_CINEMA_SB150.ir CC0) */
	{ "SB150", IR_PROTO_NEC, 0x86ff, {
		[IR_POWER] = IR_K(0x1b), [IR_MUTE] = IR_K(0x2a), [IR_SOURCE] = IR_K(0x10),
		[IR_VOLUME_UP] = IR_K(0x14), [IR_VOLUME_DOWN] = IR_K(0x13),
	} },

	/* [47] Edifier Speaker — NEC 10 E7 (Flipper-IRDB Speakers/Edifier/Edifier_R1280DB.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0x10e7, {
		[IR_POWER] = IR_K(0x01), [IR_MUTE] = IR_K(0x00), [IR_SOURCE] = IR_K(0x0e),
		[IR_VOLUME_UP] = IR_K(0x09), [IR_VOLUME_DOWN] = IR_K(0x0c),
		[IR_OK] = IR_K(0x14), [IR_LEFT] = IR_K(0x06), [IR_RIGHT] = IR_K(0x08),
	} },

	/* [48] Yamaha Soundbar — NEC 78 87 (Flipper-IRDB SoundBars/Yamaha/Yamaha_YAS-108.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0x7887, {
		[IR_POWER] = IR_K(0xcc), [IR_MUTE] = IR_K(0x9c), [IR_SOURCE] = IR_K(0x4a),
		[IR_VOLUME_UP] = IR_K(0x1e), [IR_VOLUME_DOWN] = IR_K(0x1f),
	} },

	/* [49] Bose Soundbar — NEC BA A0 (Flipper-IRDB SoundBars/Bose/Bose_Solo_5.ir CC0) */
	{ "标准", IR_PROTO_NEC, 0xbaa0, {
		[IR_POWER] = IR_K(0x4c), [IR_MUTE] = IR_K(0x01), [IR_SOURCE] = IR_K(0x0d),
		[IR_VOLUME_UP] = IR_K(0x03), [IR_VOLUME_DOWN] = IR_K(0x02),
		[IR_OK] = IR_K(0x55), [IR_LEFT] = IR_K(0x59), [IR_RIGHT] = IR_K(0x5a),
	} },
};
#define IR_PRESETS_COUNT        ((unsigned)(sizeof(ir_presets) / sizeof(ir_presets[0])))

static const struct ir_ac_preset ir_ac_presets[] = {
	/* [0..1] Gree AC (YAW1F/YAP1F & YBOFB) */
	{ "YAW1F / YAP1F", IR_AC_GREE_YAW1F },
	{ "YBOFB 通用",    IR_AC_GREE_YBOFB },
	/* [2] Midea / Hualing / Kelon Coolix 24-bit */
	{ "Coolix 24位",   IR_AC_COOLIX },
};
#define IR_AC_PRESETS_COUNT     ((unsigned)(sizeof(ir_ac_presets) / sizeof(ir_ac_presets[0])))

static const struct ir_brand ir_brands[] = {
	/* TV */
	{ "xiaomi_tv",    "小米电视",     "小米 / 红米电视",         IR_CAT_TV,  false,  0, 1 },
	{ "hisense_tv",   "海信电视",     "海信 / VIDAA · 2 套方案", IR_CAT_TV,  false,  1, 2 },
	{ "skyworth_tv",  "创维电视",     "创维 / 酷开 · 2 套方案",  IR_CAT_TV,  false,  3, 2 },
	{ "tcl_tv",       "TCL 电视",     "TCL / 雷鸟 · 2 套方案",   IR_CAT_TV,  false,  5, 2 },
	{ "sony_tv",      "索尼电视",     "Sony Bravia · SIRC",      IR_CAT_TV,  false,  7, 1 },
	{ "samsung_tv",   "三星电视",     "Samsung32",               IR_CAT_TV,  false,  8, 1 },
	{ "lg_tv",        "LG 电视",      "LG WebOS / 通用 NEC",     IR_CAT_TV,  false,  9, 1 },
	{ "changhong_tv", "长虹电视",     "长虹通用 NEC",            IR_CAT_TV,  false, 10, 1 },
	{ "haier_tv",     "海尔电视",     "海尔 · 2 套方案",         IR_CAT_TV,  false, 11, 2 },
	{ "philips_tv",   "飞利浦电视",   "Philips · RC5 / NEC",     IR_CAT_TV,  false, 13, 2 },

	/* Set-Top Box */
	{ "cmcc_box",      "移动机顶盒",   "移动魔百盒 · 8 套方案",   IR_CAT_STB, false, 15, 8 },
	{ "xiaomi_box",    "小米盒子",     "Xiaomi MiBox",            IR_CAT_STB, false, 23, 1 },
	{ "telecom_iptv",  "电信 IPTV",    "中国电信魔盒 · 2 套方案", IR_CAT_STB, false, 24, 2 },
	{ "huawei_iptv",   "华为机顶盒",   "华为 IPTV / 悦盒",        IR_CAT_STB, false, 26, 1 },
	{ "zte_iptv",      "中兴机顶盒",   "中兴 IPTV",               IR_CAT_STB, false, 27, 1 },
	{ "skyworth_iptv", "创维机顶盒",   "创维 IPTV",               IR_CAT_STB, false, 28, 1 },

	/* Air Conditioner */
	{ "gree_ac",  "格力空调", "格力 / 晶弘 / 大松 · 2 套方案", IR_CAT_AC, true, 0, 2 },
	{ "midea_ac", "美的空调", "美的 / 华凌 / 科龙 · Coolix",   IR_CAT_AC, true, 2, 1 },

	/* Fan */
	{ "midea_fan",     "美的 / 艾美特风扇", "美的 / 艾美特 / 先锋 · 3 套方案", IR_CAT_FAN, false, 29, 3 },
	{ "honeywell_fan", "霍尼韦尔风扇",      "Honeywell 塔扇 / 冷风扇",         IR_CAT_FAN, false, 32, 1 },
	{ "daewoo_fan",    "大宇 / 通用塔扇",   "大宇 / 通用 NEC · 2 套方案",      IR_CAT_FAN, false, 33, 2 },
	{ "woozoo_fan",    "爱丽思循环扇",      "Iris / Woozoo",                   IR_CAT_FAN, false, 35, 1 },
	{ "aux_fan",       "奥克斯风扇",        "奥克斯通用 NEC",                  IR_CAT_FAN, false, 36, 1 },

	/* Projector & Audio */
	{ "xgimi_proj",    "极米投影仪", "XGIMI · 2 套方案",        IR_CAT_AV, false, 37, 2 },
	{ "epson_proj",    "爱普生投影仪", "Epson · 2 套方案",      IR_CAT_AV, false, 39, 2 },
	{ "benq_proj",     "明基投影仪", "BenQ · 2 套方案",         IR_CAT_AV, false, 41, 2 },
	{ "jmgo_proj",     "坚果投影仪", "JMGO",                    IR_CAT_AV, false, 43, 1 },
	{ "sony_audio",    "索尼音响",   "Sony 功放 / 回音壁",      IR_CAT_AV, false, 44, 1 },
	{ "jbl_audio",     "JBL 音响",   "JBL Cinema · 2 套方案",   IR_CAT_AV, false, 45, 2 },
	{ "edifier_audio", "漫步者音响", "Edifier R1280DB 等",      IR_CAT_AV, false, 47, 1 },
	{ "yamaha_audio",  "雅马哈音响", "Yamaha YAS 回音壁",       IR_CAT_AV, false, 48, 1 },
	{ "bose_audio",    "Bose 音响",  "Bose Solo 回音壁",        IR_CAT_AV, false, 49, 1 },
};
#define IR_BRANDS_COUNT         ((unsigned)(sizeof(ir_brands) / sizeof(ir_brands[0])))

static inline const struct ir_brand *
ir_brand_by_id(const char *id)
{
	if (id == NULL) {
		return NULL;
	}
	for (unsigned i = 0; i < IR_BRANDS_COUNT; i++) {
		if (strcmp(ir_brands[i].id, id) == 0) {
			return &ir_brands[i];
		}
	}
	return NULL;
}

static inline const struct ir_preset *
ir_preset_for(const struct ir_brand *brand, unsigned index)
{
	if (brand == NULL || brand->is_ac || index >= brand->preset_count) {
		return NULL;
	}
	return &ir_presets[brand->preset_offset + index];
}

static inline const struct ir_ac_preset *
ir_ac_preset_for(const struct ir_brand *brand, unsigned index)
{
	if (brand == NULL || !brand->is_ac || index >= brand->preset_count) {
		return NULL;
	}
	return &ir_ac_presets[brand->preset_offset + index];
}

static inline bool
ir_preset_has_key(const struct ir_preset *preset, enum ir_key key)
{
	return preset != NULL && key < IR_KEYS && (preset->codes[key] & IR_KEY_VALID) != 0;
}

static inline bool
ir_brand_has_key_any(const struct ir_brand *brand, enum ir_key key)
{
	if (brand == NULL || brand->is_ac || key >= IR_KEYS) {
		return false;
	}
	for (unsigned i = 0; i < brand->preset_count; i++) {
		if (ir_preset_has_key(&ir_presets[brand->preset_offset + i], key)) {
			return true;
		}
	}
	return false;
}

/*
 * Encode a key from a button-matrix preset into /dev/hakios-ir timings.
 * `held` emits protocol-native repeat frames (NEC repeat, single SIRC frame, full frame otherwise).
 * `toggle` supplies the Philips RC5 toggle bit (caller flips on each new press).
 */
static inline bool
ir_preset_frame(struct hakios_ir_frame *out, const struct ir_preset *preset, enum ir_key key, bool held, bool toggle)
{
	uint32_t entry;
	enum ir_proto proto;
	uint16_t addr;
	uint8_t cmd;

	if (!ir_preset_has_key(preset, key)) {
		return false;
	}
	entry = preset->codes[key];
	proto = (entry & IR_KEY_OVERRIDE) ? (enum ir_proto)((entry >> 24) & 0x0fu) : preset->proto;
	addr = (entry & IR_KEY_OVERRIDE) ? (uint16_t)((entry >> 8) & 0xffffu) : preset->address;
	cmd = (uint8_t)(entry & 0xffu);

	switch (proto) {
	case IR_PROTO_MITV:
		ir_mitv(out, (uint8_t)addr, cmd, key == IR_POWER ? 8u : 3u);
		return true;
	case IR_PROTO_NEC:
		if (held) {
			ir_nec_repeat(out);
		} else {
			const uint8_t bytes[4] = { (uint8_t)(addr >> 8), (uint8_t)(addr & 0xffu), cmd, (uint8_t)~cmd };

			ir_nec(out, bytes);
		}
		return true;
	case IR_PROTO_NECX: {
		const uint8_t bytes[4] = { (uint8_t)(addr >> 8), (uint8_t)(addr & 0xffu), cmd, (uint8_t)~cmd };

		ir_necx(out, bytes);
		return true;
	}
	case IR_PROTO_SIRC12:
		ir_sirc(out, addr, cmd, 12u, held ? 1u : 3u);
		return true;
	case IR_PROTO_SIRC15:
		ir_sirc(out, addr, cmd, 15u, held ? 1u : 3u);
		return true;
	case IR_PROTO_SIRC20:
		ir_sirc(out, addr, cmd, 20u, held ? 1u : 3u);
		return true;
	case IR_PROTO_RC5:
		ir_rc5(out, (uint8_t)addr, cmd, toggle);
		return true;
	case IR_PROTO_NONE:
	default:
		return false;
	}
}

#endif /* IR_DB_H */
