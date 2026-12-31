/*
 * Where the fields of a CS35L41 amplifier's fuses go, from the file tools/cs35l41-trims.py makes on the computer that
 * assembles the image: "CS41TRM1", how many fields the first and the second table have (16 bits each), then eight bytes a
 * field: its register, its lowest bit, its size, two zeros; little-endian.
 *
 * The tables are Linux's (umi_cs35l41_otp.h, GPL-2.0-only) and this kernel is under Apple's licence: they are given to it as
 * a file and not compiled into it. Up to kit 1.15 they were.
 */
#ifndef UMI_CS35L41_TRIMS_H
#define UMI_CS35L41_TRIMS_H

/* The fields of the chip's map `id' in FIELDS, and how many; 0: no such map, or the file is none. */
static inline unsigned
umi_cs35l41_trim_fields(const uint8_t *file, uint64_t size, uint32_t id, const uint8_t **fields)
{
	static const char magic[8] = { 'C', 'S', '4', '1', 'T', 'R', 'M', '1' };
	unsigned first, second, bits = 80;
	const bool one = id == 1 || id == 8;

	if (file == NULL || size < 12 || !(one || id == 2 || id == 6)) return 0;
	for (unsigned i = 0; i < sizeof(magic); i++) {
		if (file[i] != (uint8_t)magic[i]) return 0;
	}
	first = file[8] | (unsigned)file[9] << 8;
	second = file[10] | (unsigned)file[11] << 8;
	if (size != 12 + 8ull * (first + second)) return 0;
	*fields = file + 12 + (one ? 0 : 8 * first);
	for (unsigned i = 0; i < (one ? first : second); i++) {
		const uint8_t *f = *fields + 8 * i;

		if (f[5] == 0 || f[5] > 32 || f[4] + f[5] > 32 || (f[0] & 3) != 0 || (bits += f[5]) > 1024) return 0;
	}
	return one ? first : second;
}

#endif
