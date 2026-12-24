/*
 * An Exynos 990's display controller, as far as showing a frame by its address goes. S-Boot leaves a window over the
 * whole panel, fed by a channel that cannot scale; the window server's frames are smaller than the panel. The channel
 * that can scale (5: Samsung's VGRFS, its fetching half at 0x19096000 and its scaling half at 0x19046000) is set up for
 * the frame, and the window told to take its picture from there. Registers and their order are those of Samsung's
 * cal_9830 (dpp_reg.c, decon_reg.c); all of them are double-buffered and take at the refresh after the controller is
 * asked to look at them, whose request bits read 0 again from then on.
 *
 * What the two channels fetch goes through a memory unit of their own (SysMMU 7, off as S-Boot leaves it). On, it turns
 * their 32-bit addresses into any of the phone's: a table of 4096 megabytes, each a word. The firmware's framebuffer keeps
 * its address in it, this kernel's frames get addresses from REACH on. Registers: Samsung's exynos-iommu-reg.h; how its
 * TLB is divided among the channels: the phone's device tree (sysmmu@19100000, tlb_property).
 *
 * The filter is Catmull-Rom over four pixels each way: an enlargement needs no more, and stays sharp.
 *
 * The Note20 Ultra's panel can refresh a hundred and twenty times a second, at 1080x2316: exynos_panel.h has how the panel
 * and the link to it are told, hakios_exynos_scan_fast() is the change. The firmware's framebuffer then goes through the
 * scaler as well, and everything is put back before the loader has the panel again.
 *
 * The panel keeps the last frame it was sent and shows it by itself (a command-mode one). A picture that stands is sent
 * STILL_FRAMES times more and then no longer: the controller, the memory it reads and the link have nothing to do till
 * the next one is shown (scan_still=0: sent for ever, as S-Boot has it).
 *
 * How bright the panel is, is a number it is sent over the same link (hakios_exynos_panel_light(), for board/backlight.c).
 */
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "exynos_dpp.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "colour_core.h"
#include "exynos_panel.h"

#define DECON                   0x19050000ull
#define DECON_SIZE              0x6000u                 /* (the encoders' halves of it included) */
#define GLOBAL_CONTROL          0x000u
#define IDLE                    (1u << 5)               /* there: no frame is on its way out */
#define TRIGGER                 0x070u                  /* what starts a frame: the panel's own word that it refreshes */
#define TRIGGER_SHUT            (1u << 4)
#define INT_ENABLE              0x040u                  /* 0: on at all; 12, 13: a frame begun, a frame done */
#define INT_PENDING             0x04cu                  /* (written back: seen) */
#define INT_ON                  (1u << 0)
#define INT_FRAME_BEGUN         (1u << 12)
#define INT_FRAME_DONE          (1u << 13)
#define FRAME_BEGUN_INTID       (32 + 254)              /* INTREQ__DPU_DECON0_FRAME_START */
#define FRAME_DONE_INTID        (32 + 253)              /* INTREQ__DPU_DECON0_FRAME_DONE */
#define DATA_PATH_0             0x214u                  /* four bits a window; the lowest: it is on */
#define DATA_PATH_1             0x218u                  /* ...; the channel that feeds it */
#define UPDATE_REQ              0x060u
#define UPDATE_GLOBAL           (1u << 31)
#define UPDATE_COLOUR           (1u << 28)
#define DATA_PATH_2             0x230u                  /* 14:12 what the picture goes through on its way out */
#define THROUGH                 (7u << 12)
#define THROUGH_COLOUR          (2u << 12)              /* ...the colour block, whose registers are here: */
#define C_CONTROL               0x2000u
#define C_CURVES                (1u << 2)               /* its three curves are on */
#define C_SIZE                  0x2004u
#define C_CURVE(c, i)           (0x2134u + 0x84 * (c) + 4 * (i))        /* two of its points in a word, 0 to 256 each: the panel is an 8-bit one */
#define CURVE_WORDS             33                      /* 65 points, 4 of 256 apart */
#define WIN_CONTROL_0(w)        (0x1000u + 0x30 * (w))  /* the window's own alpha in bits 23:16, how it is laid on 11:8 */
#define WIN_CONTROL_1(w)        (0x1004u + 0x30 * (w))  /* what each side of that is multiplied by */
#define WIN_START(w)            (0x1008u + 0x30 * (w))
#define WIN_END(w)              (0x100cu + 0x30 * (w))
#define WINDOWS                 6
#define LAID_AS_SAID            0xdu                    /* WIN_CONTROL_0's 11:8: by the factors in WIN_CONTROL_1 */
#define TIMES_ALPHA0            0x6u                    /* a factor there: the window's own alpha */

#define FETCH(c)                (0x19091000ull + 0x1000 * (c))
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

#define SCALE(c)                (0x19041000ull + 0x1000 * (c))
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

#define UNIT                    0x19100000ull           /* the memory unit of channels 0 and 5 */
#define UNIT_SIZE               0x9000u
#define U_CTRL                  0x000u
#define U_CTRL_VM               0x8000u                 /* (a unit for virtual machines has these a second time) */
#define U_ON                    0x5u
#define U_BLOCK                 0x7u
#define U_OFF                   0x3u
#define U_CFG                   0x004u
#define U_CFG_VM                0x8004u
#define U_TABLE                 0x00cu                  /* the table's address / 4096 */
#define U_FORGET                0x010u                  /* 1: all it remembers of the table */
#define U_VM                    0x8000u                 /* ...both are here in a unit with virtual machines */
#define U_FAULTS                0x060u
#define U_FAULTS_SEEN           0x064u
#define U_FAULT_AT              0x070u
#define U_FAULT_AT_VM           0x1000u
#define U_CAN                   0x870u
#define U_CAN_MORE              (1u << 11)              /* there is a second word of what it can do */
#define U_CAN_1                 0x874u                  /* 31:28 how the TLB is divided (0: by port), 11:4 its parts */
#define U_NO_BLOCK              (1u << 15)
#define U_HAS_VM                (1u << 14)
#define U_TLB(n, r)             (0x2000u + 0x20 * (n) + (r))    /* 4 how it reads ahead, 8 which channels, 0x14 their names */
#define U_TLB_CFG               0x000000eeu
#define U_TLB_MATCH             0xffff0300u
#define MEGABYTE                0x100000ull
#define SECTION(phys)           ((uint32_t)((phys) >> 4) | 2)
#define REACH                   0x100u                  /* the first of this kernel's frames' megabytes, of 4096 */
#define FAULT                   (1u << 31)              /* (among a channel's errors) */

static vm_offset_t decon, fetch, scale;
static uint64_t firmware;                               /* the framebuffer S-Boot left on the panel, its channel and window */
static uint32_t panel_w, panel_h, window, firmware_channel;
static uint32_t shown_w, shown_h, shown_pixels, shown_light;
static uint32_t colour[3], colour_shown[3] = { COLOUR_PCC_ONE, COLOUR_PCC_ONE, COLOUR_PCC_ONE };        /* 0: not asked for */
static uint32_t firmware_w, firmware_h;                 /* its framebuffer, whatever size the panel now has */
static bool fast;                                       /* the panel is at 120 */

#define ENTRIES                 4096u
static uint32_t room[2 * ENTRIES] __attribute__((aligned(4096)));       /* (what is asked of the linker beyond a page, it does not do) */
static uint32_t *table;                                 /* in it, at a whole 16 KB of the memory, as the unit wants it */
static vm_offset_t unit;
static uint32_t unit_vm, reached = REACH;               /* where the VM's registers are; the next free megabyte */
static struct { uint64_t phys, length; uint32_t at; } range[8];
static unsigned ranges;

static uint32_t link_taken;                             /* the link to the panel: one at a time */
static enum { PANEL_NOT_LOOKED_AT, PANEL_KNOWN, PANEL_ANOTHER } panel_state;
static uint32_t light_found, light_sent;                /* the panel's number for its brightness, S-Boot's and the last one sent */

#define STILL_FRAMES            12u
static uint32_t still_frames = STILL_FRAMES, sent_again;        /* (the trigger's lock is over the second) */
static uint64_t shown_phys;

/*
 * The trigger, shut while anybody wants it shut: for a while, so that something can be changed between two frames, and as
 * long as there is nothing new to send. Set from threads and from the interrupt.
 */
enum { SHUT_FOR_CHANGE = 1, SHUT_STILL = 2, SHUT_ASLEEP = 4 };
static uint32_t trigger_busy, trigger_shut;

#ifdef HAKIOS_MMIO_TEST
#define interrupts(on)          (on)
#else
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
#define interrupts(on)          ml_set_interrupts_enabled(on)
#endif

static void
trigger(uint32_t shut, uint32_t open, bool sent)
{
	const boolean_t were_on = interrupts(FALSE);
	uint32_t before;

	while (__atomic_exchange_n(&trigger_busy, 1, __ATOMIC_ACQUIRE) != 0) {
		__builtin_arm_yield();
	}
	if (sent && ++sent_again >= still_frames && still_frames != 0 && (shown_phys != firmware || shown_light == 0)) {
		shut |= SHUT_STILL;
	} else if ((open & SHUT_STILL) != 0) {
		sent_again = 0;
	}
	before = trigger_shut;
	trigger_shut = (before | shut) & ~open;
	if ((trigger_shut != 0) != (before != 0)) {
		const uint32_t now = rd(decon + TRIGGER);

		wr(decon + TRIGGER, trigger_shut != 0 ? now | TRIGGER_SHUT : now & ~TRIGGER_SHUT);
	}
	__atomic_store_n(&trigger_busy, 0, __ATOMIC_RELEASE);
	(void)interrupts(were_on);
}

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
	decon = ml_io_map(DECON, DECON_SIZE);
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
	panel_w = firmware_w = width;
	panel_h = firmware_h = height;
	fast = false;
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
	shown_phys = framebuffer;
	panel_state = PANEL_NOT_LOOKED_AT;
	trigger_shut = 0;
	(void)PE_parse_boot_argn("scan_still", &still_frames, sizeof(still_frames));
	shown_light = 255;                              /* (the firmware's window is as bright as it goes) */
	return true;
}

static void
unit_off(vm_offset_t u)
{
	if (unit_vm != 0) {
		wr(u + U_CTRL_VM, U_OFF);
	}
	wr(u + U_CTRL, U_OFF);
}

/* The unit switched on, with the firmware's framebuffer (on the panel as this happens) where it was. */
static bool
unit_start(void)
{
	static const struct { uint32_t cfg, name; } parts[] = {
		{ 0x10a, 0 }, { 0x1010a, 0x1c0004 }, { 0x101aa, 0x1c0010 }, { 0x101aa, 0x1c0014 }, { 0x1016a, 0x1c0018 }, { 0x1016a, 0x1c001c },
	};
	const uint64_t whole = (uint64_t)firmware_w * firmware_h * 4;
	const vm_offset_t u = ml_io_map(UNIT, UNIT_SIZE);
	const uint32_t can = rd(u + U_CAN), can_1 = (can & U_CAN_MORE) != 0 ? rd(u + U_CAN_1) : 0;

	hakios_say("scan: the memory unit: %x, can %x %x, control %x\n", rd(u + 0x34), can, can_1, rd(u + U_CTRL));
	if ((can & U_CAN_MORE) == 0 || firmware + whole > 1ull << 32 || (firmware & (MEGABYTE - 1)) != 0) {
		return false;
	}
	table = room + ((0x4000 - (kvtophys((vm_offset_t)room) & 0x3fff)) & 0x3fff) / sizeof(room[0]);
	for (uint64_t at = 0; at < whole; at += MEGABYTE) {
		table[(firmware + at) / MEGABYTE] = SECTION(firmware + at);
	}
	FlushPoC_DcacheRegion((vm_offset_t)table, ENTRIES * sizeof(table[0]));
	__builtin_arm_dsb(0xf);
	unit_vm = (can_1 & U_HAS_VM) != 0 ? U_VM : 0;
	if ((can_1 & U_NO_BLOCK) == 0) {
		wr(u + U_CTRL, U_BLOCK);
	}
	for (uint32_t n = 0; can_1 >> 28 == 0 && n < 6 && n < (can_1 >> 4 & 0xff); n++) {
		wr(u + U_TLB(n, 4), parts[n].cfg & U_TLB_CFG);
		if (n != 0) {                           /* (the first is everybody's) */
			wr(u + U_TLB(n, 8), parts[n].cfg & U_TLB_MATCH);
			wr(u + U_TLB(n, 0x14), parts[n].name);
		}
	}
	wr(u + U_CFG, 0);
	if (unit_vm != 0) {
		wr(u + U_CFG_VM, 0);
	}
	wr(u + unit_vm + U_TABLE, (uint32_t)(kvtophys((vm_offset_t)table) >> 12));
	wr(u + unit_vm + U_FORGET, 1);
	__builtin_arm_dsb(0xf);
	wr(u + U_CTRL, U_ON);
	if (unit_vm != 0) {
		wr(u + U_CTRL_VM, U_ON);
	}
	delay(34000);                                   /* (two refreshes of the panel, out of the firmware's framebuffer) */
	if (rd(u + U_FAULTS) != 0) {
		hakios_say("scan: the memory unit does not find the framebuffer: fault %x at %x, table at %llx: off again\n", rd(u + U_FAULTS),
		    rd(u + (unit_vm != 0 ? U_FAULT_AT_VM : U_FAULT_AT)), (unsigned long long)kvtophys((vm_offset_t)table));
		unit_off(u);
		wr(u + U_FAULTS_SEEN, rd(u + U_FAULTS));
		return false;
	}
	unit = u;
	return true;
}

bool
hakios_exynos_scan_reach(uint64_t phys, uint64_t length)
{
	const uint32_t count = (uint32_t)((length + MEGABYTE - 1) / MEGABYTE);

	if ((phys & (MEGABYTE - 1)) != 0 || ranges == sizeof(range) / sizeof(range[0]) || reached + count > firmware / MEGABYTE ||
	    (unit == 0 && !unit_start())) {
		return false;
	}
	range[ranges].phys = phys;
	range[ranges].length = length;
	range[ranges++].at = reached * (uint32_t)MEGABYTE;
	for (uint32_t i = 0; i < count; i++) {
		table[reached + i] = SECTION(phys + i * MEGABYTE);
	}
	FlushPoC_DcacheRegion((vm_offset_t)&table[reached], count * sizeof(table[0]));
	__builtin_arm_dsb(0xf);
	wr(unit + unit_vm + U_FORGET, 1);
	reached += count;
	return true;
}

/* where the controller sees PHYS; 0: nowhere */
static uint32_t
seen_at(uint64_t phys)
{
	for (unsigned i = 0; i < ranges; i++) {
		if (phys >= range[i].phys && phys < range[i].phys + range[i].length) {
			return range[i].at + (uint32_t)(phys - range[i].phys);
		}
	}
	return unit == 0 && phys < 1ull << 32 ? (uint32_t)phys : 0;
}

/*
 * The panel's refresh. The panel is a command-mode one: it says by a wire of its own (TE) that a refresh begins, the
 * controller sends it a frame then, and says so by an interrupt; by another, that the frame is over. S-Boot leaves both
 * let through. What they are for: the time, taken as they come -- the window server is told of the panel's own refreshes
 * (MiniIOMobileFramebuffer.cpp) and not of a timer's, which drifts against them.
 */
static struct {
	uint32_t turn;                                  /* odd while the interrupt writes */
	uint32_t count;
	uint64_t began, sending;
} refresh;
static bool refresh_ours;
static uint32_t refresh_rushed;

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);

static void
refresh_interrupt(__unused void *context, uint32_t intid)
{
	const uint32_t bit = intid == FRAME_BEGUN_INTID ? INT_FRAME_BEGUN : INT_FRAME_DONE;
	const uint64_t now = mach_absolute_time();
	static uint64_t last[2];
	uint64_t *before = &last[bit == INT_FRAME_DONE], least;

	wr(decon + INT_PENDING, bit);
	nanoseconds_to_absolutetime(3 * NSEC_PER_MSEC, &least);
	/* (no panel refreshes 300 times a second: an interrupt that does not go away is shut) */
	if (now - *before < least && ++refresh_rushed > 200) {
		wr(decon + INT_ENABLE, rd(decon + INT_ENABLE) & ~(INT_FRAME_BEGUN | INT_FRAME_DONE));
		return;
	}
	*before = now;
	__atomic_add_fetch(&refresh.turn, 1, __ATOMIC_ACQ_REL);
	if (bit == INT_FRAME_BEGUN) {
		refresh.began = now;
		refresh.count++;
	} else if (refresh.began != 0) {
		refresh.sending = now - refresh.began;
	}
	__atomic_add_fetch(&refresh.turn, 1, __ATOMIC_RELEASE);
	if (bit == INT_FRAME_DONE) {
		trigger(0, 0, true);
	}
}

bool
hakios_exynos_refresh_start(void)
{
	const struct hakios_board *board = hakios_board();

	if (refresh_ours) {
		return true;
	}
	if (board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return false;
	}
	if (decon == 0) {
		decon = ml_io_map(DECON, DECON_SIZE);
	}
	wr(decon + INT_PENDING, INT_FRAME_BEGUN | INT_FRAME_DONE);
	if (gic_v3_spi_attach(FRAME_BEGUN_INTID, false, refresh_interrupt, NULL) != KERN_SUCCESS ||
	    gic_v3_spi_attach(FRAME_DONE_INTID, false, refresh_interrupt, NULL) != KERN_SUCCESS) {
		hakios_say("scan: the controller's interrupts are not to be had\n");
		return false;
	}
	wr(decon + INT_ENABLE, rd(decon + INT_ENABLE) | INT_ON | INT_FRAME_BEGUN | INT_FRAME_DONE);
	refresh_ours = true;
	return true;
}

bool
hakios_exynos_refresh(uint32_t *count, uint64_t *began, uint64_t *sending)
{
	uint32_t turn;
	uint64_t old;

	if (!refresh_ours) {
		return false;
	}
	do {
		turn = __atomic_load_n(&refresh.turn, __ATOMIC_ACQUIRE);
		*count = refresh.count;
		*began = refresh.began;
		*sending = refresh.sending;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
	} while ((turn & 1) != 0 || turn != __atomic_load_n(&refresh.turn, __ATOMIC_RELAXED));
	nanoseconds_to_absolutetime(200 * NSEC_PER_MSEC, &old);
	return *began != 0 && *sending != 0 && mach_absolute_time() - *began < old;
}

static void
controller_go(void)
{
	trigger(0, SHUT_FOR_CHANGE, false);
}

/* No frame is begun any more, and the one being sent is over. False: it does not end (40 ms), and all goes on as before. */
static bool
controller_stop(void)
{
	trigger(SHUT_FOR_CHANGE, 0, false);
	spin_us(50);                                    /* (one begun just before is seen to have been) */
	for (unsigned waited = 0; waited < 4000; waited++) {
		if ((rd(decon + GLOBAL_CONTROL) & IDLE) != 0) {
			return true;
		}
		spin_us(10);
	}
	hakios_say("scan: the controller does not come to rest: %x, trigger %x\n", rd(decon + GLOBAL_CONTROL), rd(decon + TRIGGER));
	controller_go();
	return false;
}

/* The controller at rest, the panel made the other way: the picture after it is the firmware's framebuffer. */
static bool
turn(bool to_fast)
{
	const bool done = panel_to(decon, to_fast);

	fast = to_fast;
	panel_w = panel_ways[fast].w;
	panel_h = panel_ways[fast].h;
	shown_w = 0;                                    /* (the scaler's settings are for the other size) */
	wr(decon + WIN_END(window), size(panel_w - 1, panel_h - 1));
	hakios_exynos_scan_show(firmware, firmware_w, firmware_h, firmware_w * 4, shown_light);
	controller_go();
	return done;
}

/* How long a refresh takes, in microseconds, by six of them; 0: they do not come. */
static uint32_t
refresh_us(void)
{
	uint32_t first = 0, count;
	uint64_t since = 0, began, sending, ns;

	for (unsigned waited = 0; waited < 200; waited++) {
		if (hakios_exynos_refresh(&count, &began, &sending)) {
			if (since == 0) {
				first = count;
				since = began;
			} else if (count - first >= 6) {
				absolutetime_to_nanoseconds((began - since) / (count - first), &ns);
				return (uint32_t)(ns / NSEC_PER_USEC);
			}
		}
		sleep_ms(1);
	}
	return 0;
}


static bool
link_take(void)
{
	for (unsigned waited = 0; __atomic_exchange_n(&link_taken, 1, __ATOMIC_ACQUIRE) != 0; waited++) {
		if (waited == 500) {
			return false;
		}
		sleep_ms(1);
	}
	return true;
}

static void
link_leave(void)
{
	__atomic_store_n(&link_taken, 0, __ATOMIC_RELEASE);
}

/* Is it the panel exynos_panel.h knows, as S-Boot leaves it? Asked once. False with it not known yet: the controller did not stop. */
static bool
panel_ready(void)
{
	uint8_t level[2] = { 0 };

	if (panel_state != PANEL_NOT_LOOKED_AT) {
		return panel_state == PANEL_KNOWN;
	}
	if (firmware_w != panel_ways[0].w || firmware_h != panel_ways[0].h || !panel_look(decon)) {
		panel_state = PANEL_ANOTHER;
		return false;
	}
	if (!controller_stop()) {
		return false;
	}
	panel_state = panel_is_known() ? PANEL_KNOWN : PANEL_ANOTHER;
	if (panel_state == PANEL_KNOWN && panel_ask(PANEL_LIGHT_NOW, level, sizeof(level)) == sizeof(level)) {
		light_found = (uint32_t)(level[0] & 3) << 8 | level[1];
		hakios_say("panel: its light is %u of %u\n", light_found, PANEL_LIGHT_MOST);
	}
	controller_go();
	return panel_state == PANEL_KNOWN;
}

/* (with the controller stopped) */
static bool
light_send(uint32_t number)
{
	const uint8_t set[] = { 2, 0x53, 0x29, 3, 0x51, (uint8_t)(number >> 8), (uint8_t)number, 0 };

	return panel_send_all(panel_open) && panel_send_all(set) && panel_send_all(panel_close);
}

/*
 * The panel's sleep.  With the display off its picture is black, and it still refreshes itself: when it has been so for
 * panel_rest= milliseconds (2000; 0: never), it is told to stop altogether.  What it was told before stays in it, its picture does not: it is woken,
 * made the way it was, given its light and a picture, and only then let show it.  Some 40 ms, all with the link taken.
 */
#define PANEL_ASLEEP_LEAST_MS   120             /* (before it may be woken) */
static const uint8_t panel_off[] = { 1, 0x28, 0 }, panel_in[] = { 1, 0x10, 0 }, panel_out[] = { 1, 0x11, 0 }, panel_on[] = { 1, 0x29, 0 };
static volatile bool panel_dark;
static bool panel_asleep;
static uint64_t panel_slept;
static uint32_t panel_sleeps;
static uint32_t panel_rest_ms = 2000;
static thread_call_t panel_rest_call;

static void
panel_rest(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (!link_take()) {
		return;
	}
	if (panel_dark && !panel_asleep && panel_ready() && controller_stop()) {
		panel_asleep = panel_send_all(panel_off) && panel_send_all(panel_in);
		panel_slept = mach_absolute_time();
		if (panel_sleeps++ < 3) {
			hakios_say("panel: %s\n", panel_asleep ? "it sleeps" : "it is not to be told to sleep");
		}
		trigger(panel_asleep ? SHUT_ASLEEP : 0, SHUT_FOR_CHANGE, false);
	}
	link_leave();
}

static void
panel_rest_soon(void)
{
	uint64_t wait;

	if (panel_rest_call == NULL) {
		(void)PE_parse_boot_argn("panel_rest", &panel_rest_ms, sizeof(panel_rest_ms));
		panel_rest_call = thread_call_allocate(panel_rest, NULL);
	}
	if (panel_rest_ms != 0 && panel_rest_call != NULL) {
		nanoseconds_to_absolutetime((uint64_t)panel_rest_ms * NSEC_PER_MSEC, &wait);
		thread_call_enter_delayed(panel_rest_call, mach_absolute_time() + wait);
	}
}

static bool
panel_wake(uint32_t number)
{
	uint64_t ns;
	bool done;

	absolutetime_to_nanoseconds(mach_absolute_time() - panel_slept, &ns);
	if (ns < PANEL_ASLEEP_LEAST_MS * NSEC_PER_MSEC) {
		sleep_ms(PANEL_ASLEEP_LEAST_MS - (uint32_t)(ns / NSEC_PER_MSEC));
	}
	done = panel_send_all(panel_out);
	sleep_ms(10);
	done = done && panel_to(decon, fast) && (number == 0 || light_send(number));
	panel_asleep = false;
	trigger(0, SHUT_ASLEEP | SHUT_FOR_CHANGE | SHUT_STILL, false);
	sleep_ms(20);                                   /* (a picture in it) */
	if (controller_stop()) {
		done = panel_send_all(panel_on) && done;
		controller_go();
	}
	return done;
}

void
hakios_exynos_panel_dark(bool dark)
{
	panel_dark = dark;
	if (firmware == 0) {
		return;
	}
	if (dark) {
		panel_rest_soon();
	} else if (link_take()) {
		if (panel_asleep && !panel_wake(light_sent != 0 ? light_sent : light_found)) {
			hakios_say("panel: it does not wake as it should\n");
		}
		link_leave();
	}
}

int
hakios_exynos_panel_light(uint32_t number)
{
	bool done = false;

	number = number > PANEL_LIGHT_MOST ? PANEL_LIGHT_MOST : number;
	if (firmware == 0 || !link_take()) {
		return 0;
	}
	if (panel_asleep) {
		done = true;                            /* (it is told when it is woken) */
	} else if (panel_ready()) {
		/* (a frame takes half a refresh: slept through, not waited for) */
		for (unsigned waited = 0; waited < 8 && (rd(decon + GLOBAL_CONTROL) & IDLE) == 0; waited++) {
			sleep_ms(1);
		}
		if (controller_stop()) {
			done = light_send(number);
			controller_go();
		}
	}
	link_leave();
	if (done) {
		light_sent = number;
	}
	return panel_state == PANEL_ANOTHER ? -1 : done;
}

static bool
scan_fast(void)
{
	const uint32_t wanted = 1000000 / panel_ways[1].hz;
	uint32_t us;

	if (fast || !hakios_exynos_refresh_start() || !panel_ready() || !controller_stop()) {
		return false;
	}
	if (turn(true)) {
		sleep_ms(30);                           /* (what is known of the refresh is of the way before, till then) */
		us = refresh_us();
		if (us > wanted - wanted / 20 && us < wanted + wanted / 20) {
			hakios_say("scan: the panel is %ux%u and refreshes every %u us\n", panel_w, panel_h, us);
			return true;
		}
		hakios_say("scan: the panel at %u refreshes every %u us: back to %u\n", panel_ways[1].hz, us, panel_ways[0].hz);
	}
	if (controller_stop()) {
		turn(false);
	}
	return false;
}

bool
hakios_exynos_scan_fast(void)
{
	bool done;

	if (firmware == 0 || !link_take()) {
		return false;
	}
	done = scan_fast();
	link_leave();
	return done;
}

void
hakios_exynos_scan_stop(void)
{
	if (panel_asleep) {                             /* (at the end of a run: nobody else runs, and nobody can wait) */
		(void)panel_send_all(panel_out);
		spin_us(10000);
		(void)panel_send_all(panel_on);
		panel_asleep = false;
		trigger(0, SHUT_ASLEEP | SHUT_STILL, false);
	}
	if (fast && controller_stop()) {                /* (the loader's picture is as big as the firmware's) */
		turn(false);
	}
	if (light_sent != 0 && light_found != 0 && controller_stop()) {
		(void)light_send(light_found);
		controller_go();
	}
	still_frames = 0;                               /* (what comes next draws into the firmware's framebuffer and tells nobody) */
	trigger(0, SHUT_STILL, false);
	if (refresh_ours) {                             /* (nobody is there for them from here on) */
		wr(decon + INT_ENABLE, rd(decon + INT_ENABLE) & ~(INT_FRAME_BEGUN | INT_FRAME_DONE));
		wr(decon + INT_PENDING, INT_FRAME_BEGUN | INT_FRAME_DONE);
		refresh_ours = false;
	}
	if (unit == 0) {
		return;
	}
	/* (called with everything else stopped: the clock is watched, two refreshes at most) */
	for (unsigned i = 0; i < 340 && !hakios_exynos_scan_taken(); i++) {
		delay(100);
	}
	delay(17000);                                   /* (the frame it was taken in, fetched to its end) */
	unit_off(unit);
	unit = 0;
}

/*
 * Night Shift and True Tone: iOS's matrix. The block's curves take each colour by itself, and what iOS asks for is each colour
 * made weaker by itself; what a row takes of another colour is left out. It is shown with the next frame.
 */
bool
hakios_exynos_colour(const int64_t matrix[9])
{
	uint32_t made[9];
	bool neutral;

	if (firmware == 0 || !colour_matrix(matrix, made, &neutral)) {
		return false;
	}
	for (unsigned c = 0; c < 3; c++) {
		__atomic_store_n(&colour[c], neutral ? COLOUR_PCC_ONE : made[3 * c] + made[3 * c + 1] + made[3 * c + 2], __ATOMIC_RELEASE);
	}
	return true;
}

/* What the frame that is about to be shown needs of it: the bit of UPDATE_REQ, or nothing. */
static uint32_t
colour_frame(void)
{
	bool other = false, on = false;

	for (unsigned c = 0; c < 3; c++) {
		const uint32_t wanted = __atomic_load_n(&colour[c], __ATOMIC_ACQUIRE);

		other |= wanted != 0 && wanted != colour_shown[c];
		colour_shown[c] = wanted != 0 ? wanted : colour_shown[c];
		on |= colour_shown[c] != COLOUR_PCC_ONE;
	}
	if (!other) {
		return 0;
	}
	for (unsigned c = 0; c < 3; c++) {
		for (unsigned i = 0; i < CURVE_WORDS; i++) {
			const uint32_t first = 8 * i, second = i < CURVE_WORDS - 1 ? first + 4 : 0;     /* (more than 256 wraps round) */
			const uint32_t half = COLOUR_PCC_ONE / 2;

			wr(decon + C_CURVE(c, i), (first * colour_shown[c] + half) / COLOUR_PCC_ONE |
			    (second * colour_shown[c] + half) / COLOUR_PCC_ONE << 16);
		}
	}
	wr(decon + C_SIZE, size(panel_w, panel_h));
	wr(decon + C_CONTROL, (rd(decon + C_CONTROL) & ~C_CURVES) | (on ? C_CURVES : 0));
	wr(decon + DATA_PATH_2, (rd(decon + DATA_PATH_2) & ~THROUGH) | (on ? THROUGH_COLOUR : 0));
	return UPDATE_COLOUR;
}

void
hakios_exynos_scan_show(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride, uint32_t light)
{
	/* (its own channel cannot scale; the scaler's sees it at the same address, by the table or without) */
	const bool own = phys == firmware && !fast;
	const uint32_t channel = own ? firmware_channel : SCALER, at = own ? 0 : phys == firmware ? (uint32_t)phys : seen_at(phys);

	if (!own) {
		if (at == 0) {
			hakios_say("scan: a frame at %llx, out of the controller's reach: not shown\n", (unsigned long long)phys);
			return;
		}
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
		wr(fetch + F_BASE, at);
	}
	if (light != shown_light) {
		/* the window laid on black by its own alpha: colour and alpha times alpha 0, nothing of what is under it */
		wr(decon + WIN_CONTROL_0(window), (rd(decon + WIN_CONTROL_0(window)) & ~(0xffu << 16 | 0xfu << 8)) | light << 16 | LAID_AS_SAID << 8);
		wr(decon + WIN_CONTROL_1(window), TIMES_ALPHA0 << 24 | TIMES_ALPHA0 << 8);
		shown_light = light;
	}
	wr(decon + DATA_PATH_1, (rd(decon + DATA_PATH_1) & ~(7u << (4 * window))) | channel << (4 * window));
	const uint32_t colours = colour_frame();
	__builtin_arm_dsb(0xf);                         /* (the frame in memory before the controller is told of it) */
	wr(decon + UPDATE_REQ, UPDATE_GLOBAL | colours | 1u << window);
	shown_phys = phys;
	trigger(0, SHUT_STILL, false);
}

bool
hakios_exynos_scan_taken(void)
{
	return (rd(decon + UPDATE_REQ) & (UPDATE_GLOBAL | 1u << window)) == 0;
}

uint32_t
hakios_exynos_scan_errors(void)
{
	const uint32_t said = rd(fetch + F_IRQ), faults = unit != 0 ? rd(unit + U_FAULTS) : 0;
	static unsigned told;

	wr(fetch + F_IRQ, said);
	if (faults != 0) {
		if (told++ < 8) {
			hakios_say("scan: the memory unit's fault %x at %x\n", faults, rd(unit + (unit_vm != 0 ? U_FAULT_AT_VM : U_FAULT_AT)));
		}
		wr(unit + U_FAULTS_SEEN, faults);
	}
	return (said & F_IRQ_BAD) | (faults != 0 ? FAULT : 0);
}
