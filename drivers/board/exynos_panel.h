/*
 * The Galaxy Note20 Ultra's panel (Samsung's S6E3HAC, revisions from 0x52 on) in its two ways: 1440x3088 sixty times a
 * second, as S-Boot leaves it, and 1080x2316 a hundred and twenty times. It has no way that is both. For exynos_dpp.c alone.
 *
 * A way is three things that must agree: the panel's own settings, sent to it over its link (DSI, commands); the link's
 * (DSIM: how long a line is, how many there are); and the display controller's (DECON: the picture's size, and its two
 * encoders', which compress each half of a line to a third). The caller stops the controller between two frames, then
 * panel_to(), and the first frame after that is the other way's.
 *
 * The commands are the ones Samsung's own kernel sends this panel: written down on the phone, both ways, on 22 December
 * 2026 (its panel driver's log of what it sends, under TWRP), but for the panel's own slowing down when nothing moves,
 * which is left off at 120. The registers and what goes in them: Samsung's cal_9830 (decon_reg.c, dsim_reg.c), facts, no
 * code. What S-Boot left in them is looked at first (panel_look()): a phone where it is not what these rules make for
 * 1440x3088 is not one they are known for, and its panel is left at sixty. On the way back what was found is put back.
 *
 * One of the panel's voltages (Samsung's VBIAS) is not the same both ways, nor from one panel to the next: each was
 * measured in the factory and has its own in a flash chip beside it, on a bus of its own (SPI 20). It is only ever read.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h) and hakios_say().
 */
#ifndef HAKIOS_EXYNOS_PANEL_H
#define HAKIOS_EXYNOS_PANEL_H

#include "exynos_pins.h"
#include "exynos_spi.h"
#include "kernel.h"
#include "time.h"

/* ---- the link: Samsung's DSIM 0 ---- */

#define LINK                    0x190c0000ull
#define L_UNDERRUN              0x34
#define L_LINES                 0x30
#define L_THRESHOLD             0x38            /* bytes of a line there before it is begun */
#define L_SIZE                  0x3c
#define L_HAPPENED              0x50            /* (written back: seen) */
#define L_ANSWERED              (1u << 18)
#define L_HEADER                0x58            /* the packet's kind, two bytes, and bit 24: an answer is wanted */
#define L_ANSWER_WANTED         (1u << 24)
#define L_PAYLOAD               0x5c
#define L_ANSWER                0x60
#define L_QUEUES                0x68
#define L_NO_ANSWER             (1u << 12)
#define L_ALL_SENT              (1u << 10 | 1u << 8)    /* no header and no payload waits */
#define L_SLICES                0x78
#define L_TE_STABLE             0x84
#define L_TE_WINDOW             0x88            /* 31:16 no refresh is looked for before, 15:0 nor after */
#define L_MHZ                   1170            /* the wires' bits a second each, in millions */

#define DSI_LONG                0x39
#define DSI_READ                0x06
#define DSI_ANSWER_SIZE         0x37
#define DSI_COMPRESS            0x07
#define DSI_PPS                 0x0a

static vm_offset_t panel_link;

/* One packet: its kind and what is in it, or two bytes. False: it did not leave in 50 ms. */
static bool
panel_header(uint8_t kind, uint8_t first, uint8_t second, uint32_t more)
{
	wr(panel_link + L_HEADER, kind | (uint32_t)first << 8 | (uint32_t)second << 16 | more);
	for (unsigned waited = 0; waited < 5000; waited++) {
		if ((rd(panel_link + L_QUEUES) & L_ALL_SENT) == L_ALL_SENT) {
			return true;
		}
		spin_us(10);
	}
	hakios_say("panel: a packet does not leave: %x %x, queues %x\n", kind, first, rd(panel_link + L_QUEUES));
	return false;
}

static bool
panel_send(uint8_t kind, const uint8_t *bytes, uint32_t length)
{
	for (uint32_t i = 0; i < length; i += 4) {
		uint32_t word = 0;

		for (uint32_t b = 0; b < 4 && i + b < length; b++) {
			word |= (uint32_t)bytes[i + b] << (8 * b);
		}
		wr(panel_link + L_PAYLOAD, word);
	}
	return panel_header(kind, (uint8_t)length, (uint8_t)(length >> 8), 0);
}

/* A list of commands: each its length, then itself; the end: a length of 0. */
static bool
panel_send_all(const uint8_t *list)
{
	for (; list[0] != 0; list += 1 + list[0]) {
		if (!panel_send(DSI_LONG, list + 1, list[0])) {
			return false;
		}
	}
	return true;
}

/* COUNT bytes of what the panel says at one of its registers; the number that came. */
static uint32_t
panel_ask(uint8_t at, uint8_t *to, uint32_t count)
{
	uint32_t got = 0;

	for (unsigned i = 0; i < 64 && (rd(panel_link + L_QUEUES) & L_NO_ANSWER) == 0; i++) {
		(void)rd(panel_link + L_ANSWER);
	}
	wr(panel_link + L_HAPPENED, L_ANSWERED);
	if (!panel_header(DSI_ANSWER_SIZE, (uint8_t)count, 0, 0) || !panel_header(DSI_READ, at, 0, L_ANSWER_WANTED)) {
		return 0;
	}
	for (unsigned waited = 0; waited < 5000 && (rd(panel_link + L_HAPPENED) & L_ANSWERED) == 0; waited++) {
		spin_us(10);
	}
	for (unsigned i = 0; i < 64 && got == 0 && (rd(panel_link + L_QUEUES) & L_NO_ANSWER) == 0; i++) {
		const uint32_t first = rd(panel_link + L_ANSWER), kind = first & 0xff;
		const uint32_t length = kind == 0x1a || kind == 0x1c ? first >> 8 & 0xffff : kind == 0x12 || kind == 0x22 ? 2 :
		    kind == 0x11 || kind == 0x21 ? 1 : 0;       /* (others: what it thinks of the link) */
		uint32_t word = first >> 8;

		for (uint32_t b = 0; b < length; b++) {
			if (length > 2 && b % 4 == 0) {
				word = rd(panel_link + L_ANSWER);
			}
			if (b < count) {
				to[got++] = (uint8_t)(word >> (8 * (b % 4)));
			}
		}
	}
	return got;
}

/* ---- the panel ---- */

#define PANEL_VOLTAGES          14
#define PANEL_LIGHT_MOST        0x3ffu          /* (a mode for the sun aside) */
#define PANEL_LIGHT_NOW         0x52            /* what its 0x51 was told last */
#define PANEL_FIRST_REVISION    0x52            /* (the ones before have other timings) */

/* The encoders' settings as the panel is told them (a DSC "PPS"), as far as they are not 0. */
#define PPS_LENGTH              128
#define PPS_ENCODING            0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38, \
	                        0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40, \
	                        0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6, \
	                        0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4

static const struct panel_way {
	uint32_t w, h, hz;
	uint32_t underrun;                      /* the link's L_UNDERRUN (the device tree's cmd_underrun_lp_ref) */
	uint8_t pps[PPS_LENGTH];
	uint8_t size[40], rate[32], count[8];
} panel_ways[2] = {
	{
		1440, 3088, 60, 0x14cc,
		{ 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x0c, 0x10, 0x05, 0xa0, 0x00, 0xc1, 0x02, 0xd0, 0x02, 0xd0,
		  0x02, 0x00, 0x02, 0x68, 0x00, 0x20, 0x15, 0x8b, 0x00, 0x0a, 0x00, 0x0c, 0x00, 0x80, 0x00, 0x66, PPS_ENCODING },
		{ 5, 0x2a, 0, 0, 0x05, 0x9f,    5, 0x2b, 0, 0, 0x0c, 0x0f,      2, 0xba, 0x01,
		  6, 0xb9, 0x09, 0x0c, 0x20, 0x0c, 0x3f,
		  3, 0xb0, 0x06, 0xbd,  10, 0xbd, 0x00, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 0x00 },
		{ 18, 0xf2, 0xc3, 0xb4, 0x04, 0x14, 0x01, 0x20, 0x00, 0x10, 0x10, 0x00, 0x14, 0xbc, 0x20, 0x00, 0x30, 0x0f, 0xe0,
		  3, 0xb0, 0x12, 0x6a,  3, 0x6a, 0x00, 0x0f },
		{ 3, 0x60, 0x00, 0x00 },
	}, {
		1080, 2316, 120, 0x1e56,
		{ 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x0c, 0x04, 0x38, 0x00, 0xc1, 0x02, 0x1c, 0x02, 0x1c,
		  0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x12, 0xd7, 0x00, 0x07, 0x00, 0x0c, 0x00, 0x80, 0x00, 0x87, PPS_ENCODING },
		/* (0xbd: Samsung's has 0x0a, 0x14 here -- down to 11 refreshes a second when nothing moves; this is "never fewer") */
		{ 5, 0x2a, 0, 0, 0x04, 0x37,    5, 0x2b, 0, 0, 0x09, 0x0b,      2, 0xba, 0x02,
		  6, 0xb9, 0x09, 0x0c, 0x20, 0x0c, 0x3f,
		  3, 0xb0, 0x06, 0xbd,  10, 0xbd, 0x00, 0x00, 0x10, 0x00, 0x01, 0, 0, 0, 0x01 },
		{ 18, 0xf2, 0xc1, 0xb4, 0x04, 0x00, 0x01, 0x20, 0x00, 0x10, 0x10, 0x00, 0x14, 0xbc, 0x20, 0x00, 0x10, 0x10, 0x00,
		  3, 0xb0, 0x12, 0x6a,  3, 0x6a, 0x21, 0x0f },
		{ 3, 0x60, 0x08, 0x00 },
	},
};
#define PANEL_SLICE             193u            /* lines the encoders take at a time */

static const uint8_t panel_open[] = { 3, 0x9f, 0xa5, 0xa5, 3, 0xf0, 0x5a, 0x5a, 0 };
static const uint8_t panel_close[] = { 2, 0xf7, 0x0f, 3, 0xf0, 0xa5, 0xa5, 3, 0x9f, 0x5a, 0x5a, 0 };
static const uint8_t panel_slow_down[] = { 3, 0xb0, 0x13, 0xbd, 2, 0xbd, 0x41, 0 };
/* lines a refresh takes, the picture's and the empty ones, and how long the pixels are dark in it: for either way */
static const uint8_t panel_timing[] = {
	3, 0xb0, 0x2b, 0xb1, 3, 0xb1, 0x0c, 0x60, 3, 0xb0, 0x3d, 0xb1, 3, 0xb1, 0x0c, 0x60,
	3, 0xb0, 0x43, 0xb1, 3, 0xb1, 0x0c, 0x40, 3, 0xb0, 0x55, 0xb1, 3, 0xb1, 0x0c, 0x40,
	3, 0xb0, 0x3f, 0xb1, 3, 0xb1, 0x0c, 0x22, 3, 0xb0, 0x57, 0xb1, 3, 0xb1, 0x0c, 0x02,
	3, 0xb0, 0x41, 0xb1, 3, 0xb1, 0x02, 0x00, 3, 0xb0, 0x59, 0xb1, 3, 0xb1, 0x01, 0xf8, 0
};

/* ---- its voltages, in the flash chip ---- */

#define VOLTAGES_AT             0x0f0000u
#define VOLTAGES_ROWS           6               /* at 60: above freezing, below, below -15 degrees; at 120 the same */
#define VOLTAGES_SUM            (VOLTAGES_ROWS * PANEL_VOLTAGES)        /* two bytes: all the rows' together, and the last two */
#define VOLTAGES_THERE          (VOLTAGES_SUM + 2)                      /* 1: written */
#define VOLTAGES_LAST           (VOLTAGES_THERE + 1)                    /* one more voltage, at 60 and at 120 */
#define VOLTAGES_SIZE           (VOLTAGES_LAST + 2)
#define FLASH_READ              0x03

static struct exynos_spi panel_flash = {
	.name = "panel", .at = 0x15d20000, .mode_at = 0x15c22010, .clocks_at = 0x15c00000, .gates = { 0x2084, 0x2088, 0x2064 },
	.request = 0x3044, .divider = 0x1820, .source = 0x1020, .ratio = 15, .fifo = 64,
};
static uint8_t panel_voltages[2][PANEL_VOLTAGES + 1];
static bool panel_voltages_known;

static bool
panel_read_voltages(void)
{
	static uint8_t out[4 + VOLTAGES_SIZE], in[4 + VOLTAGES_SIZE];
	const uint8_t *row = in + 4;
	uint32_t sum = 0;
	bool done;

	if (!exynos_pins_map() || !spi_map(&panel_flash)) {
		return false;
	}
	for (unsigned bank = 4; bank <= 7; bank++) {            /* gpm4-0 to gpm7-0: the bus's four */
		exynos_pin_function(EXYNOS_PIN(PINS_CMGP, bank * 0x20, 0), 2);
		exynos_pin_set_field(EXYNOS_PIN(PINS_CMGP, bank * 0x20, 0), BANK_PULL, 0);
	}
	spi_on(&panel_flash);
	out[0] = FLASH_READ;
	out[1] = (uint8_t)(VOLTAGES_AT >> 16);
	out[2] = (uint8_t)(VOLTAGES_AT >> 8);
	out[3] = (uint8_t)VOLTAGES_AT;
	spi_select(&panel_flash, true);
	done = spi_transfer(&panel_flash, out, in, sizeof(out));
	spi_select(&panel_flash, false);
	for (unsigned i = 0; i < VOLTAGES_SUM; i++) {
		sum += row[i];
	}
	sum += row[VOLTAGES_LAST] + row[VOLTAGES_LAST + 1];
	if (!done || row[VOLTAGES_THERE] != 1 || (sum & 0xffff) != ((uint32_t)row[VOLTAGES_SUM] << 8 | row[VOLTAGES_SUM + 1])) {
		hakios_say("panel: its flash chip has no voltages: %02x %02x %02x %02x, sum %x, said %02x%02x, there %x\n", row[0], row[1], row[2],
		    row[3], sum, row[VOLTAGES_SUM], row[VOLTAGES_SUM + 1], row[VOLTAGES_THERE]);
		return false;
	}
	/* (the row above freezing: a phone in use is warmer than the air) */
	for (unsigned fast = 0; fast < 2; fast++) {
		memcpy(panel_voltages[fast], row + fast * VOLTAGES_ROWS / 2 * PANEL_VOLTAGES, PANEL_VOLTAGES);
		panel_voltages[fast][PANEL_VOLTAGES] = row[VOLTAGES_LAST + fast];
	}
	hakios_say("panel: its voltages: %02x %02x %02x %02x at 60, %02x %02x %02x %02x at 120\n", panel_voltages[0][0], panel_voltages[0][1],
	    panel_voltages[0][2], panel_voltages[0][3], panel_voltages[1][0], panel_voltages[1][1], panel_voltages[1][2], panel_voltages[1][3]);
	return true;
}

/* ---- the controller's and the link's settings for a way ---- */

#define PANEL_SETTINGS          32
struct panel_setting {
	uint32_t at;                            /* LINK's: from OF_LINK on */
	uint32_t value;
	bool must;                              /* found different, the phone is not one this is known for */
};
#define OF_LINK                 0x10000u
static uint32_t panel_found[PANEL_SETTINGS];

static uint32_t
panel_settings(const struct panel_way *way, struct panel_setting *s)
{
	const uint32_t half = way->w / 2, third = half / 3;     /* an encoder's line: pixels, and bytes / 3 once compressed */
	const uint32_t refresh = L_MHZ * 100 / way->hz;
	uint32_t n = 0;

	s[n++] = (struct panel_setting){ 0x0a0, way->h << 16 | way->w, true };          /* the picture */
	s[n++] = (struct panel_setting){ 0x200, way->h << 16 | way->w, true };          /* what is behind it */
	s[n++] = (struct panel_setting){ 0x120, way->h << 16 | third, true };           /* the way out: both encoders' */
	s[n++] = (struct panel_setting){ 0x124, third, true };
	s[n++] = (struct panel_setting){ 0x128, PANEL_SLICE << 16 | third, true };
	for (uint32_t encoder = 0x4000; encoder <= 0x5000; encoder += 0x1000) {
		s[n++] = (struct panel_setting){ encoder + 0x0c, 3u << 12 | third, true };      /* pixels in the last three, threes */
		for (uint32_t i = 4; i < 36; i += 4) {
			if (i == 8) {                   /* the picture's width: half of it is this encoder's */
				s[n++] = (struct panel_setting){ encoder + 0x20 + i, half << 16 | PANEL_SLICE, true };
			} else if (i != 16) {           /* (there: how late the panel begins, which an encoder keeps its own of) */
				s[n++] = (struct panel_setting){ encoder + 0x20 + i, (uint32_t)way->pps[i] << 24 |
				    (uint32_t)way->pps[i + 1] << 16 | (uint32_t)way->pps[i + 2] << 8 | way->pps[i + 3], true };
			}
		}
	}
	s[n++] = (struct panel_setting){ OF_LINK + L_THRESHOLD, 2 * third, true };
	s[n++] = (struct panel_setting){ OF_LINK + L_SIZE, way->h << 16 | 2 * third, true };
	s[n++] = (struct panel_setting){ OF_LINK + L_LINES, way->h, true };
	s[n++] = (struct panel_setting){ OF_LINK + L_SLICES, half << 16 | half, true };
	s[n++] = (struct panel_setting){ OF_LINK + L_UNDERRUN, way->underrun, false };
	s[n++] = (struct panel_setting){ OF_LINK + L_TE_STABLE, way->w * 2 / 100, false };
	/* (a refresh is looked for from 95 hundredths of one to 110, counted in sixteens of the wires' bits) */
	s[n++] = (struct panel_setting){ OF_LINK + L_TE_WINDOW, (refresh * 95 / 16) << 16 | refresh * 110 / 16, false };
	return n;
}

static vm_offset_t
panel_setting_at(vm_offset_t controller, const struct panel_setting *s)
{
	return s->at >= OF_LINK ? panel_link + s->at - OF_LINK : controller + s->at;
}

/* Is this the phone, set as S-Boot sets it? With the controller (0x6000 bytes of it) running or not; nothing is changed. */
static bool
panel_look(vm_offset_t controller)
{
	struct panel_setting s[PANEL_SETTINGS];
	const uint32_t n = panel_settings(&panel_ways[0], s);
	bool known = true;

	panel_link = ml_io_map(LINK, 0x1000);
	if (panel_link == 0) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		panel_found[i] = rd(panel_setting_at(controller, &s[i]));
		if (panel_found[i] != s[i].value) {
			hakios_say("panel: %s %x is %x, not %x%s\n", s[i].at >= OF_LINK ? "the link's" : "the controller's", s[i].at & 0xffff,
			    panel_found[i], s[i].value, s[i].must ? "" : " (it may be)");
			known = known && !s[i].must;
		}
	}
	panel_voltages_known = known && panel_read_voltages();
	return known;
}

/* The panel's own word for what it is. With the controller stopped. */
static bool
panel_is_known(void)
{
	uint8_t id[3] = { 0 };
	const uint32_t got = panel_ask(0x04, id, sizeof(id));

	hakios_say("panel: it is a %02x %02x %02x (%u bytes)\n", id[0], id[1], id[2], got);
	return got == sizeof(id) && id[0] == 0x81 && id[1] == 0x04 && id[2] >= PANEL_FIRST_REVISION;
}

/*
 * All three made the other way (FAST: 1080x2316 at 120). With the controller stopped between two frames; what it is set
 * to it takes with the next request. False: a command did not leave, and nothing after it was done.
 */
static bool
panel_to(vm_offset_t controller, bool fast)
{
	const struct panel_way *way = &panel_ways[fast];
	struct panel_setting s[PANEL_SETTINGS];
	const uint32_t n = panel_settings(way, s);
	static const uint8_t on = 1;

	if (!panel_send_all(panel_open)) {
		return false;
	}
	if (panel_voltages_known) {
		/* (between the fourteen and the last one are seven that are 0) */
		static const uint8_t to[] = { 3, 0xb0, 0x29, 0xf4, 0 };
		uint8_t volts[1 + PANEL_VOLTAGES + 7 + 1] = { 0xf4 };

		memcpy(volts + 1, panel_voltages[fast], PANEL_VOLTAGES);
		volts[sizeof(volts) - 1] = panel_voltages[fast][PANEL_VOLTAGES];
		if (!panel_send_all(to) || !panel_send(DSI_LONG, volts, sizeof(volts))) {
			return false;
		}
	}
	spin_us(1000000 / panel_ways[!fast].hz);        /* (Samsung's waits for the panel's next refresh here) */
	if (!panel_header(DSI_COMPRESS, on, 0, 0) || !panel_send(DSI_PPS, way->pps, PPS_LENGTH) || !panel_send_all(way->size) ||
	    !panel_send_all(panel_slow_down) || !panel_send_all(way->rate) || !panel_send_all(panel_timing) || !panel_send_all(way->count) ||
	    !panel_send_all(panel_close)) {
		return false;
	}
	for (uint32_t i = 0; i < n; i++) {
		wr(panel_setting_at(controller, &s[i]), fast ? s[i].value : panel_found[i]);
	}
	return true;
}

#endif /* HAKIOS_EXYNOS_PANEL_H */
