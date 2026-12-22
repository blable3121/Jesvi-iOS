/*
 * An Exynos 990's display controller, as far as showing a frame by its address goes. S-Boot leaves a window over the
 * whole panel, fed by a channel that cannot scale; the window server's frames are smaller than the panel. The channel
 * that can scale (5: Samsung's VGRFS, its fetching half at 0x19046000 and its scaling half at 0x19096000) is set up for
 * the frame, and the window told to take its picture from there. Registers and their order are those of Samsung's
 * cal_9830 (dpp_reg.c, decon_reg.c); all of them are double-buffered and take at the refresh after the controller is
 * asked to look at them, whose request bits read 0 again from then on.
 *
 * The filter is Catmull-Rom over four pixels each way: an enlargement needs no more, and stays sharp.
 */
#include <mach/mach_types.h>
#include <sys/systm.h>

#include "board.h"
#include "exynos_dpp.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"

#define DECON                   0x19050000ull
#define DATA_PATH_0             0x214u                  /* four bits a window; the lowest: it is on */
#define DATA_PATH_1             0x218u                  /* ...; the channel that feeds it */
#define UPDATE_REQ              0x060u
#define UPDATE_GLOBAL           (1u << 31)
#define WIN_CONTROL_0(w)        (0x1000u + 0x30 * (w))  /* the window's own alpha in bits 23:16, how it is laid on 11:8 */
#define WIN_CONTROL_1(w)        (0x1004u + 0x30 * (w))  /* what each side of that is multiplied by */
#define WIN_START(w)            (0x1008u + 0x30 * (w))
#define WIN_END(w)              (0x100cu + 0x30 * (w))
#define WINDOWS                 6
#define LAID_AS_SAID            0xdu                    /* WIN_CONTROL_0's 11:8: by the factors in WIN_CONTROL_1 */
#define TIMES_ALPHA0            0x6u                    /* a factor there: the window's own alpha */

#define FETCH(c)                (0x19041000ull + 0x1000 * (c))
#define F_IRQ                   0x004u                  /* 26:16 what happened (written back: seen), 11:1 the masks, 0 on */
#define F_IRQ_SEEN              (0x7fbu << 16)
#define F_IRQ_MASKS             (0x7fbu << 1)
#define F_IRQ_BAD               (1u << 26 | 1u << 21 | 1u << 19 | 1u << 17)     /* address, settings, bus, stuck */
#define F_IN_CON                0x008u                  /* 31:24 the alpha of all of it, 23:16 reads at once */
#define F_FORMAT                (0x3fu << 8)
#define F_FORMAT_X              (4u << 8)               /* the 32-bit formats 0 to 3 with their alpha looked past: 4 to 7 */
#define F_SRC_SIZE              0x010u
#define F_SRC_OFFSET            0x014u
#define F_IMG_SIZE              0x018u
#define F_BASE                  0x040u                  /* (the second plane's after it) */
#define F_IN_USE                0x800u                  /* the same registers as the channel uses them this frame */
#define FETCH_CHANNELS          6

#define SCALE(c)                (0x19091000ull + 0x1000 * (c))
#define S_IRQ                   0x004u
#define S_IRQ_MASKS             (0x21u << 1)
#define S_IN_CON                0x008u
#define S_IN_FORMAT             0xfu                    /* the format (0: 8 bits a colour) and whose alpha (0: the channel's) */
#define S_IMG_SIZE              0x018u
#define S_SCALED_SIZE           0x02cu
#define S_H_RATIO               0x044u
#define S_V_RATIO               0x048u
#define S_V_COEF(p, t, x)       (0x200u + 4 * (p) + 0x24 * (t) + 0x200 * (x))
#define S_H_COEF(p, t, x)       (0x290u + 4 * (p) + 0x24 * (t) + 0x200 * (x))
#define PHASES                  9                       /* of 16: the others are these mirrored */

#define SCALER                  5u

static vm_offset_t decon, fetch, scale;
static uint64_t firmware;                               /* the framebuffer S-Boot left on the panel, its channel and window */
static uint32_t panel_w, panel_h, window, firmware_channel;
static uint32_t shown_w, shown_h, shown_pixels, shown_light;

static uint32_t
size(uint32_t w, uint32_t h)
{
	return h << 16 | w;
}

/* The weight, of 512, of the pixel AT (-1 to 2) from the one left of a point PHASE sixteenths on. */
static int32_t
weight(int32_t phase, int32_t at)
{
	const int32_t t = phase, one = 16;
	int32_t w;                                      /* of 2 * 16^3 */

	switch (at) {
	case -1: w = -t * t * t + 2 * one * t * t - one * one * t; break;
	case 0:  w = 3 * t * t * t - 5 * one * t * t + 2 * one * one * one; break;
	case 1:  w = -3 * t * t * t + 4 * one * t * t + one * one * t; break;
	default: w = t * t * t - one * t * t; break;
	}
	return w / 16;
}

static void
scaler_filter(void)
{
	for (int32_t p = 0; p < PHASES; p++) {
		for (int32_t t = 0; t < 8; t++) {
			int32_t w = t >= 2 && t <= 5 ? weight(p, t - 3) : 0;

			if (t == 3) {                   /* (what the divisions lost: the four are 512 together) */
				w = 512 - weight(p, -1) - weight(p, 1) - weight(p, 2);
			}
			for (uint32_t x = 0; x < 2; x++) {
				wr(scale + S_H_COEF(p, t, x), (uint32_t)w);
				if (t >= 2 && t <= 5) {
					wr(scale + S_V_COEF(p, t - 2, x), (uint32_t)w);
				}
			}
		}
	}
}

/* (into the log) the words of LENGTH bytes from FROM that are not 0 */
static void
words(const char *what, vm_offset_t from, uint32_t first, uint32_t length)
{
	char line[220];
	int used = 0;

	line[0] = 0;
	for (uint32_t at = first; at < first + length && used < (int)sizeof(line) - 24; at += 4) {
		const uint32_t w = rd(from + at);

		if (w != 0) {
			used += snprintf(line + used, sizeof(line) - (size_t)used, " %x=%x", at, w);
		}
	}
	hakios_say("scan: %s:%s\n", what, line);
}

bool
hakios_exynos_scan_start(uint64_t framebuffer, uint32_t width, uint32_t height)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on, channels, in_con = 0;

	if (board == NULL || strcmp(board->soc, "exynos990") != 0 || framebuffer == 0) {
		return false;
	}
	decon = ml_io_map(DECON, 0x2000);
	on = rd(decon + DATA_PATH_0);
	channels = rd(decon + DATA_PATH_1);
	for (window = 0; window < WINDOWS; window++) {
		vm_offset_t from;

		firmware_channel = channels >> (4 * window) & 7;
		if ((on >> (4 * window) & 1) == 0 || firmware_channel >= FETCH_CHANNELS) {
			continue;
		}
		from = ml_io_map(FETCH(firmware_channel), 0x1000);
		hakios_say("scan: window %u, %x to %x, from channel %u: %x at %x, format %x; trigger %x, alpha %x %x\n", window,
		    rd(decon + WIN_START(window)), rd(decon + WIN_END(window)), firmware_channel, rd(from + F_IMG_SIZE), rd(from + F_BASE),
		    rd(from + F_IN_CON), rd(decon + 0x70), rd(decon + WIN_CONTROL_0(window)), rd(decon + WIN_CONTROL_1(window)));
		words("its registers", from, 0, 0x100);
		words("its registers in use", from, 0x800, 0x100);
		if ((rd(from + F_BASE) == framebuffer || rd(from + F_IN_USE + F_BASE) == framebuffer) && rd(from + F_IMG_SIZE) == size(width, height)) {
			in_con = rd(from + F_IN_CON);
			break;
		}
	}
	if (window == WINDOWS || firmware_channel == SCALER || (in_con & F_FORMAT) > (7u << 8)) {
		hakios_say("scan: no window shows the framebuffer at %llx (%08x %08x): frames are copied\n", (unsigned long long)framebuffer, on,
		    channels);
		return false;
	}
	firmware = framebuffer;
	panel_w = width;
	panel_h = height;
	fetch = ml_io_map(FETCH(SCALER), 0x1000);
	scale = ml_io_map(SCALE(SCALER), 0x1000);
	/* no interrupt of theirs is wanted, what they say is read: masked, but on, or they would not say it */
	wr(fetch + F_IRQ, F_IRQ_SEEN | F_IRQ_MASKS | 1);
	wr(scale + S_IRQ, rd(scale + S_IRQ) | S_IRQ_MASKS);
	wr(fetch + F_IN_CON, 0xffu << 24 | (in_con & (0xffu << 16 | F_FORMAT)) | F_FORMAT_X);
	wr(fetch + F_SRC_OFFSET, 0);
	wr(fetch + F_BASE + 4, 0);
	wr(scale + S_IN_CON, rd(scale + S_IN_CON) & ~S_IN_FORMAT);
	scaler_filter();
	shown_w = shown_h = shown_pixels = 0;
	shown_light = 255;                              /* (the firmware's window is as bright as it goes) */
	return true;
}

void
hakios_exynos_scan_show(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride, uint32_t light)
{
	const bool own = phys == firmware;
	const uint32_t channel = own ? firmware_channel : SCALER;

	if (!own) {
		if (width != shown_w || height != shown_h || stride / 4 != shown_pixels) {
			wr(fetch + F_SRC_SIZE, size(stride / 4, height));
			wr(fetch + F_IMG_SIZE, size(width, height));
			wr(scale + S_IMG_SIZE, size(width, height));
			wr(scale + S_SCALED_SIZE, size(panel_w, panel_h));
			wr(scale + S_H_RATIO, (uint32_t)(((uint64_t)width << 20) / panel_w));
			wr(scale + S_V_RATIO, (uint32_t)(((uint64_t)height << 20) / panel_h));
			shown_w = width;
			shown_h = height;
			shown_pixels = stride / 4;
		}
		wr(fetch + F_BASE, (uint32_t)phys);
	}
	if (light != shown_light) {
		/* the window laid on black by its own alpha: colour and alpha times alpha 0, nothing of what is under it */
		wr(decon + WIN_CONTROL_0(window), (rd(decon + WIN_CONTROL_0(window)) & ~(0xffu << 16 | 0xfu << 8)) | light << 16 | LAID_AS_SAID << 8);
		wr(decon + WIN_CONTROL_1(window), TIMES_ALPHA0 << 24 | TIMES_ALPHA0 << 8);
		shown_light = light;
	}
	wr(decon + DATA_PATH_1, (rd(decon + DATA_PATH_1) & ~(7u << (4 * window))) | channel << (4 * window));
	__builtin_arm_dsb(0xf);                         /* (the frame in memory before the controller is told of it) */
	wr(decon + UPDATE_REQ, UPDATE_GLOBAL | 1u << window);
}

bool
hakios_exynos_scan_taken(void)
{
	return (rd(decon + UPDATE_REQ) & (UPDATE_GLOBAL | 1u << window)) == 0;
}

uint32_t
hakios_exynos_scan_errors(void)
{
	const uint32_t said = rd(fetch + F_IRQ);

	wr(fetch + F_IRQ, said);
	return said & F_IRQ_BAD;
}
