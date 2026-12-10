/*
 * Included by dsu.c (and by upstream's workbench/loader_dsu_test.c, in place of its src/dsu_extents.c and src/dsu_place.c):
 * where the DSU image lies in userdata -- Android's lp_metadata in the metadata partition, read -- and its bytes
 * through its extents. Upstream HakiOS `common`'s arch/arm64/boot/src/dsu_extents.c and dsu_place.c, for the Redmi K40
 * (2026-12-01): the same but for a check of metadata's block size and the end of its last window. Needs from the
 * includer: print(), ufs_buffer[], partition_named(), memcpy(), memcmp().
 */
/*
 * (2026-12-11, issue #8, jiesenx) 4096 until then: MIUI's gsi_tool / libfiemap made a 48 GiB userdata_gsi of 7692
 * extents, which was refused without a word -- the log read as "no DSU" and /private/var was in memory. 16384 is the
 * value tested there; the tables are 16 bytes an extent (three of them here and dsu_data.c's dd_start: ~0.9 MB of
 * bss), and an lp_metadata copy of that many extents (24 bytes each) still fits ufs_buffer's 1 MB chunk.
 */
#define DSU_MAX_EXTENTS   16384
#define LP_GEOMETRY_MAGIC 0x616c4467u
#define LP_HEADER_MAGIC   0x414c5030u

struct dsu_ext {
	uint64_t sector, count;         /* in userdata, 512-byte sectors */
};
static struct dsu_ext dsu_extent[DSU_MAX_EXTENTS];
static unsigned dsu_extents;
static uint64_t dsu_bytes;
/* (2026-12-02) userdata_gsi's, the writable image beside it (dsu_data.c): from the copy system_gsi's came from */
static struct dsu_ext dsu_data_extent[DSU_MAX_EXTENTS];
static unsigned dsu_data_extents;
static uint64_t dsu_data_bytes;

/*
 * A 64-bit number of the metadata, a byte at a time: an extent is 24 bytes packed, so its sector (at 12)
 * lies on a 4-byte boundary only, and an unaligned load is no load to make (it faults in Device memory).
 */
static uint64_t
dsu_u64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--) {
		v = v << 8 | p[i];
	}
	return v;
}

/*
 * The extents of the partition `want` from one lp_metadata at `p` (its geometry first), `room` bytes of it here,
 * into out[] / *out_n / *out_bytes; 0 = none.
 */
static int
dsu_parse_named(const uint8_t *p, uint64_t room, uint64_t userdata_sectors, const char *want, struct dsu_ext *out,
    unsigned *out_n, uint64_t *out_bytes)
{
	const uint8_t *h = p + 4096;
	uint32_t header_size, tables_size, po, pn, ps, eo, en, es;
	const uint8_t *t;

	if (room < 4096 + 256 || *(const uint32_t *)h != LP_HEADER_MAGIC) {
		return 0;
	}
	header_size = *(const uint32_t *)(h + 8);
	tables_size = *(const uint32_t *)(h + 44);
	if (header_size < 128 || header_size > 256 || tables_size > room - 4096 - header_size) {
		return 0;
	}
	t = h + header_size;
	po = *(const uint32_t *)(h + 80), pn = *(const uint32_t *)(h + 84), ps = *(const uint32_t *)(h + 88);
	eo = *(const uint32_t *)(h + 92), en = *(const uint32_t *)(h + 96), es = *(const uint32_t *)(h + 100);
	if (ps < 52 || es < 24 || (uint64_t)po + (uint64_t)pn * ps > tables_size || (uint64_t)eo + (uint64_t)en * es > tables_size) {
		return 0;
	}
	for (uint32_t i = 0; i < pn; i++) {
		const uint8_t *e = t + po + (uint64_t)i * ps;
		uint32_t first, n;
		uint64_t bytes = 0;
		unsigned k = 0;

		/* the name and its terminating zero (a name of 36 bytes at most, as liblp keeps it) */
		while (k < 36 && want[k] != 0 && e[k] == (uint8_t)want[k]) {
			k++;
		}
		if (k >= 36 || want[k] != 0 || e[k] != 0) {
			continue;
		}
		first = *(const uint32_t *)(e + 40);
		n = *(const uint32_t *)(e + 44);
		/* (2026-12-11, issue #8) every refusal says which partition and why: a silent one read as "no DSU" */
		if (n > DSU_MAX_EXTENTS) {
			print("dsu: %s has %d extents, more than the %d this loader keeps: not used\n", want, (uint64_t)n,
			    (uint64_t)DSU_MAX_EXTENTS);
			return 0;
		}
		if (n == 0 || (uint64_t)first + n > en) {
			print("dsu: %s: its extents (from %d, %d of them) are not in the metadata's %d: not used\n", want, (uint64_t)first,
			    (uint64_t)n, (uint64_t)en);
			return 0;
		}
		/* every extent looked at before one is taken: a copy refused half way leaves the table of the one before it whole */
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;
			uint64_t count = dsu_u64(ex), sector = dsu_u64(ex + 12);

			/* (not "sector + count > userdata_sectors": a start or a length near 2^64 makes that sum small) */
			if (*(const uint32_t *)(ex + 8) != 0 /* linear */ || count > userdata_sectors || sector > userdata_sectors - count) {
				print("dsu: %s: extent %d is not a linear one inside userdata: not used\n", want, (uint64_t)x);
				return 0;
			}
		}
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;

			out[x].sector = dsu_u64(ex + 12);
			out[x].count = dsu_u64(ex);
			bytes += out[x].count * 512;
		}
		*out_n = n;
		*out_bytes = bytes;
		return 1;
	}
	return 0;
}

/* The extents of system_gsi from one lp_metadata at `p` (its geometry first), `room` bytes of it here; 0 = none. */
static int
dsu_parse(const uint8_t *p, uint64_t room, uint64_t userdata_sectors)
{
	return dsu_parse_named(p, room, userdata_sectors, "system_gsi", dsu_extent, &dsu_extents, &dsu_bytes);
}

/* system_gsi's extents; 1 if there is exactly one plausible copy of the metadata (older ones a rename left are taken
 * when they agree, extent by extent) */
static int
dsu_find(efi_block_io **userdata_out)
{
	efi_block_io *meta = partition_named("metadata"), *data = partition_named("userdata");
	uint64_t bs, meta_bytes, chunk = sizeof(ufs_buffer), found = 0;
	uint64_t first_bytes = 0, first_extents = 0;
	static uint8_t first_table[sizeof(dsu_extent)];         /* (the first copy's extents, each later one compared with them) */

	if (meta == NULL || data == NULL) {
		print("dsu: no %s partition\n", meta == NULL ? "metadata" : "userdata");
		return 0;
	}
	bs = meta->media->block_size;
	if (bs == 0 || bs > 64 * 1024) {
		print("dsu: metadata's blocks are %d bytes\n", bs);
		return 0;
	}
	meta_bytes = (meta->media->last_block + 1) * bs;
	for (uint64_t at = 0; at < meta_bytes; at += chunk - 64 * 1024) {
		uint64_t n = meta_bytes - at < chunk ? meta_bytes - at : chunk;

		n -= n % bs;
		if (EFI_ERROR(meta->read_blocks(meta, meta->media->media_id, at / bs, n, ufs_buffer))) {
			print("dsu: metadata read failed at %x\n", at);
			return 0;
		}
		/* only blocks in the first part of the window start a copy: the last 64 KB are read again next time */
		for (uint64_t b = 0; b + 4096 <= n && (b < chunk - 64 * 1024 || at + n == meta_bytes); b += 4096) {
			if (*(const uint32_t *)(ufs_buffer + b) != LP_GEOMETRY_MAGIC ||
			    !dsu_parse(ufs_buffer + b, n - b, (data->media->last_block + 1) * data->media->block_size / 512)) {
				continue;
			}
			print("dsu: lp_metadata at %x of metadata: system_gsi %d bytes in %d extents, the first at sector %x\n",
			    at + b, dsu_bytes, (uint64_t)dsu_extents, dsu_extent[0].sector);
			if (found++ == 0) {
				first_bytes = dsu_bytes, first_extents = dsu_extents;
				memcpy(first_table, dsu_extent, dsu_extents * sizeof(dsu_extent[0]));
				/* (2026-12-02) userdata_gsi from the same copy, if it has one (dsu_data.c) */
				dsu_data_extents = 0, dsu_data_bytes = 0;
				if (dsu_parse_named(ufs_buffer + b, n - b, (data->media->last_block + 1) * data->media->block_size / 512,
				    "userdata_gsi", dsu_data_extent, &dsu_data_extents, &dsu_data_bytes)) {
					print("dsu: and userdata_gsi %d bytes in %d extents, the first at sector %x\n", dsu_data_bytes,
					    (uint64_t)dsu_data_extents, dsu_data_extent[0].sector);
				}
			} else if (dsu_bytes != first_bytes || dsu_extents != first_extents ||
			    memcmp(first_table, dsu_extent, dsu_extents * sizeof(dsu_extent[0])) != 0) {
				print("dsu: two different copies of the metadata: not choosing\n");
				return 0;
			} else if (dsu_data_extents != 0) {
				/* a later copy must agree on userdata_gsi as well, or it is not used */
				static struct dsu_ext again[DSU_MAX_EXTENTS];
				unsigned again_n = 0;
				uint64_t again_bytes = 0;

				if (!dsu_parse_named(ufs_buffer + b, n - b, (data->media->last_block + 1) * data->media->block_size / 512,
				    "userdata_gsi", again, &again_n, &again_bytes) || again_n != dsu_data_extents ||
				    again_bytes != dsu_data_bytes || memcmp(again, dsu_data_extent, again_n * sizeof(again[0])) != 0) {
					print("dsu: the copies of the metadata differ on userdata_gsi: no data partition\n");
					dsu_data_extents = 0, dsu_data_bytes = 0;
				}
			}
		}
		if (at + n >= meta_bytes) {
			break;
		}
	}
	if (found == 0) {
		print("dsu: no lp_metadata with a system_gsi in the metadata partition\n");
		return 0;
	}
	*userdata_out = data;
	return 1;
}

/* `n` bytes of the DSU image from byte `offset` (both whole blocks), through its extents (upstream's; not used by the
 * K40 yet -- for a block device of the image, as upstream's block service has it) */
static efi_status __attribute__((unused))
dsu_read(efi_block_io *data, uint64_t offset, uint64_t n, uint8_t *dest)
{
	uint64_t bs = data->media->block_size, image_at = 0;

	if (offset > dsu_bytes || n > dsu_bytes - offset || offset % bs || n % bs) {
		return 0x8000000000000002ULL;   /* EFI_INVALID_PARAMETER */
	}
	for (unsigned x = 0; x < dsu_extents && n > 0; x++) {
		uint64_t len = dsu_extent[x].count * 512;

		while (n > 0 && offset < image_at + len) {
			uint64_t at = dsu_extent[x].sector * 512 + (offset - image_at), piece = image_at + len - offset;
			efi_status st;

			if (piece > n) {
				piece = n;
			}
			if (at % bs) {
				return 0x8000000000000002ULL;
			}
			st = data->read_blocks(data, data->media->media_id, at / bs, piece, dest);
			if (EFI_ERROR(st)) {
				return st;
			}
			dest += piece;
			offset += piece;
			n -= piece;
		}
		image_at += len;
	}
	return n == 0 ? 0 : 0x8000000000000002ULL;
}