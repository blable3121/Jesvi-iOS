/*
 * The file of a camera sensor's register tables ("RWCTAB02"), in fw/ of the small image: what components/camera/tools/
 * camsensor.py makes of a module file of Qualcomm's, samsungsensor.py of the sensor's header of Samsung's kernel. The
 * tables are the vendors' and are never in the repository.
 *
 * The head, its modes, two power sequences ("pwrup", "pwrdn": camsensor.py's kinds), how many tables there are, the tables
 * (init, res0 and on, ...). A power sequence or a table: a name of 8 bytes, how many entries, the entries.
 */
#ifndef HAKIOS_CAMERA_TAB_H
#define HAKIOS_CAMERA_TAB_H

#include <libkern/libkern.h>

struct ctab_head {
	char            magic[8];       /* "RWCTAB02" */
	uint32_t        slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct ctab_mode {
	uint32_t        width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct ctab_entry {
	uint16_t        address, data;  /* (a power sequence's: kind, value -- MCLK in kHz) */
	uint8_t         address_bytes, data_bytes, operation, zero;
	uint32_t        delay_us;
};
#define CTAB_BURST              1       /* an operation (samsungsensor.py's): in one transfer with the entry before, if that has the same address */

/* the file's parts, if it is one: false for anything else, or one cut short before its tables */
static inline bool
ctab_parse(const void *file, uint64_t size, const struct ctab_mode **modes, const uint8_t **power, const uint8_t **tables)
{
	const struct ctab_head *head = file;
	const uint8_t *at, *end = (const uint8_t *)file + size;

	if (file == NULL || size < sizeof(*head) || memcmp(head->magic, "RWCTAB02", 8) != 0 || head->modes == 0 || head->modes > 16) {
		return false;
	}
	*modes = (const struct ctab_mode *)(head + 1);
	*power = at = (const uint8_t *)(*modes + head->modes);
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct ctab_entry);
	}
	*tables = at;
	return at + 4 <= end;
}

/* the one called NAME of the BLOCKS from AT on, none past END; NULL: there is none */
static inline const struct ctab_entry *
ctab_named(const uint8_t *at, const uint8_t *end, uint32_t blocks, const char *name, uint32_t *count)
{
	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		const uint32_t n = *(const uint32_t *)(at + 8);

		if (strncmp((const char *)at, name, 8) == 0 && at + 12 + n * sizeof(struct ctab_entry) <= end) {
			*count = n;
			return (const struct ctab_entry *)(at + 12);
		}
		at += 12 + n * sizeof(struct ctab_entry);
	}
	*count = 0;
	return NULL;
}

#endif /* HAKIOS_CAMERA_TAB_H */
