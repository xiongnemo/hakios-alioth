/*
 * Flipper Zero's ".ir" files (the format of Lucaslhm/Flipper-IRDB) for irtool: every signal of a file read, and one
 * turned into a frame for /dev/hakios-ir. Copyright (c) 2026 the HakiOS authors, MIT.
 *
 *   Filetype: IR signals file
 *   Version: 1
 *   #
 *   name: Power                    name: Vol_up
 *   type: parsed                   type: raw
 *   protocol: NEC                  frequency: 38000
 *   address: 04 00 00 00           duty_cycle: 0.330000
 *   command: 08 00 00 00           data: 9024 4512 579 552 ...
 *
 * Parsed protocols known here: NEC, NECext, Samsung32, SIRC, SIRC15, SIRC20, RC5, RC5X (ir_codes.h's encoders);
 * the address and command bytes are little-endian. A raw signal goes as it is (on, off, on, ... in microseconds; its
 * duty cycle is not used: the kernel lights 40 % of every carrier cycle, as Android's HAL does).
 */
#ifndef IR_FLIPPER_H
#define IR_FLIPPER_H

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ir_codes.h"

struct ir_flipper_signal {
	char name[64];
	char type[16];                          /* "parsed" or "raw" */
	char protocol[16];
	uint8_t address[4], command[4];
	uint32_t frequency;
	uint32_t count;                         /* raw: times kept (at most HAKIOS_IR_TIMES_MAX) */
	uint32_t given;                         /* raw: times in the file */
	uint32_t times[HAKIOS_IR_TIMES_MAX];
};

/* called for every signal in the file, in order; false stops the reading */
typedef bool (*ir_flipper_visit)(const struct ir_flipper_signal *signal, void *context);

static inline char *
ir_flipper_trim(char *text)
{
	char *end;

	while (isspace((unsigned char)*text)) {
		text++;
	}
	end = text + strlen(text);
	while (end > text && isspace((unsigned char)end[-1])) {
		*--end = '\0';
	}
	return text;
}

static inline void
ir_flipper_bytes(const char *text, uint8_t out[4])
{
	char *end;

	memset(out, 0, 4);
	for (int i = 0; i < 4; i++) {
		unsigned long value = strtoul(text, &end, 16);

		if (end == text) {
			break;
		}
		out[i] = (uint8_t)value;
		text = end;
	}
}

/* Every signal of the file to `visit': 0, or -1 if the file cannot be read. */
static inline int
ir_flipper_read(const char *path, ir_flipper_visit visit, void *context)
{
	static struct ir_flipper_signal signal;
	FILE *file = fopen(path, "r");
	char *line = NULL;
	size_t size = 0;
	bool open = false, going = true;

	if (file == NULL) {
		return -1;
	}
	while (going && getline(&line, &size, file) >= 0) {
		char *colon = strchr(line, ':'), *key, *value;

		if (line[0] == '#' || colon == NULL) {
			continue;
		}
		*colon = '\0';
		key = ir_flipper_trim(line);
		value = ir_flipper_trim(colon + 1);
		if (strcmp(key, "name") == 0) {
			if (open) {
				going = visit(&signal, context);
			}
			memset(&signal, 0, sizeof(signal));
			snprintf(signal.name, sizeof(signal.name), "%s", value);
			open = true;
		} else if (!open) {
			continue;               /* (Filetype, Version) */
		} else if (strcmp(key, "type") == 0) {
			snprintf(signal.type, sizeof(signal.type), "%s", value);
		} else if (strcmp(key, "protocol") == 0) {
			snprintf(signal.protocol, sizeof(signal.protocol), "%s", value);
		} else if (strcmp(key, "address") == 0) {
			ir_flipper_bytes(value, signal.address);
		} else if (strcmp(key, "command") == 0) {
			ir_flipper_bytes(value, signal.command);
		} else if (strcmp(key, "frequency") == 0) {
			signal.frequency = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(key, "data") == 0) {
			char *at = value, *end;

			for (;;) {
				unsigned long long us = strtoull(at, &end, 10);

				if (end == at) {
					break;
				}
				if (signal.count < HAKIOS_IR_TIMES_MAX) {
					signal.times[signal.count++] = us > 0xffffffffULL ? 0xffffffffu : (uint32_t)us;
				}
				signal.given++;
				at = end;
			}
		}
	}
	if (going && open) {
		(void)visit(&signal, context);
	}
	free(line);
	fclose(file);
	return 0;
}

/* The frame of one signal: 0, or -1 with the reason in `why'. */
static inline int
ir_flipper_frame(const struct ir_flipper_signal *signal, struct hakios_ir_frame *out, char *why, size_t why_size)
{
	const char *p = signal->protocol;
	const uint8_t *a = signal->address, *c = signal->command;

	memset(out, 0, sizeof(*out));
	if (strcasecmp(signal->type, "raw") == 0) {
		if (signal->given > HAKIOS_IR_TIMES_MAX) {
			snprintf(why, why_size, "%u times: the kernel takes at most %u in a frame", signal->given, HAKIOS_IR_TIMES_MAX);
			return -1;
		}
		if (signal->count == 0) {
			snprintf(why, why_size, "a raw signal without data");
			return -1;
		}
		out->carrier_hz = signal->frequency;
		out->count = signal->count;
		memcpy(out->times_us, signal->times, signal->count * sizeof(signal->times[0]));
		return 0;
	}
	if (strcasecmp(signal->type, "parsed") != 0) {
		snprintf(why, why_size, "type \"%s\" is neither parsed nor raw", signal->type);
		return -1;
	}
	if (strcmp(p, "NEC") == 0) {
		const uint8_t bytes[4] = { a[0], (uint8_t)~a[0], c[0], (uint8_t)~c[0] };

		ir_nec(out, bytes);
	} else if (strcmp(p, "NECext") == 0) {
		const uint8_t bytes[4] = { a[0], a[1], c[0], c[1] };

		ir_nec(out, bytes);
	} else if (strcmp(p, "Samsung32") == 0) {
		ir_samsung32(out, a[0], c[0]);
	} else if (strcmp(p, "SIRC") == 0) {
		ir_sirc(out, (uint16_t)(a[0] & 0x1f), (uint8_t)(c[0] & 0x7f), 12, 3);
	} else if (strcmp(p, "SIRC15") == 0) {
		ir_sirc(out, a[0], (uint8_t)(c[0] & 0x7f), 15, 3);
	} else if (strcmp(p, "SIRC20") == 0) {
		ir_sirc(out, (uint16_t)((a[0] | a[1] << 8) & 0x1fff), (uint8_t)(c[0] & 0x7f), 20, 3);
	} else if (strcmp(p, "RC5") == 0) {
		ir_rc5(out, (uint8_t)(a[0] & 0x1f), (uint8_t)(c[0] & 0x3f), false);
	} else if (strcmp(p, "RC5X") == 0) {
		ir_rc5(out, (uint8_t)(a[0] & 0x1f), (uint8_t)((c[0] | 0x40) & 0x7f), false);
	} else {
		snprintf(why, why_size, "protocol \"%s\" is not known here (a raw capture of the key works)", p);
		return -1;
	}
	return 0;
}

#endif /* IR_FLIPPER_H */
