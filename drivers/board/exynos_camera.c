/*
 * The cameras of a Galaxy Note20 Ultra (Exynos 990) for Darwin: the front one, Samsung's S5K3J1 on four D-PHY lanes, and the
 * main one at the back, the S5KHM1 on three C-PHY trios, with the wide one beside it, the S5K2L3 on three trios as well, and the
 * zoom one, the S5K3M5 on four D-PHY lanes; the chip's receiver behind each, its writer into memory, and
 * /dev/hakios-camera (include/board/camera.h), which is served here as the SM7325 phones' driver (board/camera.c) serves it.
 *
 *   cam=1        looked at only: how the camera's supplies stand
 *   cam=2        the sensor powered once at boot and asked what it is, then all of it down again
 *   cam=5        the same, and frames for Darwin whenever somebody reads the device
 *   cam=6, 7     a device for finding out what a sensor wants (/dev/hakios-camera-try), alone or beside the frames
 *   cam_mode=N   the usual mode: 0 1824x1368 and 1984x1488, 1 3648x2736 and 4000x3000; all 30 frames a second. Else the front one's
 *                is 0, the back one's 1: its nine pixels made one lie evenly, four of those made one again do not (doubled edges)
 *
 * What is where (the phone's device tree; Samsung's cmucal-sfr.c and is-hw-csi-v5_3.h for the registers). The front one:
 *
 *   sensor     I2C 0x10 on gpp0-2 (clock) and gpp0-3; reset gpm11-0; its 26 MHz on gpc0-1 (function 2), the clock
 *              controller's CIS_CLK1
 *   lens       an AK737x at 0x0c on gpp8-0 and gpp8-1
 *   supplies   the S2MPB02's (board/s2mpb02.c): BUCK2 1.3 V, LDO16 the lens's 2.8 V, LDO15 2.95 V, LDO6 1.8 V, LDO5 1.05 V
 *   receiver   0x17040000, its PHY 0x170d2b00 with a bias block at 0x170d1000 for all of them, the PHY's reset in 0x17020500
 *   writer     0x170c2000, its interrupt the GIC's SPI 189; what comes to it is chosen in 0x17020418
 *
 * And the main one at the back (cameras[], below, has all of it for both):
 *
 *   sensor     I2C 0x10 on gpp5-2 and gpp5-3; reset gpm22-0; its 26 MHz on gpc0-0, CIS_CLK0
 *   lens       an AK737x too, at 0x0c on gpp0-0 and gpp0-1. (Its stabilizer is left without power.)
 *   supplies   BUCK2, LDO7 1.8 V, gpm0-0 lets the 2.8 V in, LDO1 1.05 V, gpb0-6 the core's, LDO14 the lens's 3.3 V, LDO10 1.8 V
 *   receiver   0x17070000, its PHY 0x170d2300
 *   writer     0x170c3000, SPI 190, chosen in 0x1702041c
 *
 * The wide one (I2C 0x10 on two pins of its own, gpm14-0 and gpm15-0) and the zoom one (0x2d, on the front one's bus) are in
 * cameras[] alike. Their lenses stay where they are: the wide one has no motor, and the zoom one's is on a bus not found yet.
 * The zoom one sends the rows of its focus pixels besides its picture (channel 1), which nobody writes.
 *
 * All of the receiver's side is one part of the chip, which has power only while frames are wanted (board/exynos_cores.c).
 * The writer knows 32 places for frames and goes round them; they are four buffers here, in the memory the loader keeps
 * below 4 GB (lowdma=), so the newest frame lies still for three frames' time: a read copies it straight from there.
 *
 * The order of it all and the PHY's settings are those of the iOS 16 port of the Galaxy S20, whose front camera this is
 * too (blable3121/Jesvi-iOS, xnu/files/bsd/dev/redwood_camera_s20.c, APSL-2.0). The sensor's tables are Samsung's, read
 * from the small image's fw/camera-s5k3j1.tab and fw/camera-s5khm1.tab (components/camera/tools/samsungsensor.py).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/camera.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/memory_types.h>

#include "board.h"
#include "cache.h"
#include "camera_tab.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC        /* (blocks that depend on one another: a write has arrived before the next is made) */
#include "mmio.h"
#include "time.h"
#define I2C_GPIO_OWN_PINS
#define I2C_GPIO_HALF_US        0       /* (these take 1 MHz; the pins' registers are slower than that by themselves) */
#include "exynos_pins.h"
#include "exynos_power.h"
#include "s2mpb02.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern vm_offset_t io_map(vm_map_offset_t phys_addr, vm_size_t size, unsigned int flags, vm_prot_t prot, bool unmappable);
extern uint64_t loader_recording[3];            /* { physical address, bytes, kernel address }: loader_return.c */

#define LENS_ADDRESS            0x0c

/* the registers' blocks: the chip's clocks, the PMU, the camera part's clocks, its system registers, writer, PHYs, receiver, SysMMUs */
enum { TOP, PMU, CLOCKS, SYSTEM, WRITERS, PHYS, RECEIVER0, RECEIVER1, RECEIVER2, RECEIVER4, MMU0, MMU1, BLOCKS };
static const struct { uint32_t at, size; } blocks[BLOCKS] = {
	{ 0x1a330000, 0x4000 }, { 0x15860000, 0x1000 }, { 0x17000000, 0x4000 }, { 0x17020000, 0x1000 }, { 0x170c0000, 0x5000 },
	{ 0x170d0000, 0x4000 }, { 0x17030000, 0x1000 }, { 0x17040000, 0x1000 }, { 0x17050000, 0x1000 }, { 0x17070000, 0x1000 },
	{ 0x17110000, 0x1000 }, { 0x17140000, 0x1000 },
};
static vm_offset_t block[BLOCKS];
#define PART                    0x1d80                          /* the camera part's power, in the PMU */
#define PART_ACCESS             0x17010204
#define PHY_LET                 (block[PMU] + 0x730)            /* [0] the PHYs' lines joined to the rest */

#define WRITER                  (block[WRITERS] + cam->writer)  /* the camera's writer's channel 0 ... */
#define WRITER_CONTROL          (WRITER + 0x00)                 /* [0] on, [1] begin at the first place */
#define WRITER_FORMAT           (WRITER + 0x04)                 /* [6:0] 7: MIPI's RAW10, four pixels in five bytes */
#define WRITER_PLACES           (WRITER + 0x10)                 /* 32 of them */
#define WRITER_NOW              (WRITER + 0x90)                 /* [0] writing, [6:2] which place */
#define WRITER_LINE             (WRITER + 0xa4)
#define WRITER_PLACES_USED      (WRITER + 0xb0)
#define WRITER_COMMON           (WRITER + 0x400)                /* ... and what its channels share */
#define WRITER_INPUT            (WRITER_COMMON + 0x00)
#define WRITER_ASKS             (WRITER_COMMON + 0x04)          /* which events make an interrupt */
#define WRITER_EVENTS           (WRITER_COMMON + 0x08)          /* the events; a one takes one back */
#define WRITER_STOP             (WRITER_COMMON + 0x14)
#define WRITER_ERROR            (WRITER_COMMON + 0x18)
#define WRITER_BITS             (WRITER_COMMON + 0x1c)
#define EVENT_BEGINS            (1u << 4)
#define EVENT_ENDS              (1u << 8)
#define EVENT_STOPPED           (1u << 16)
#define EVENT_WRONG             0x01101000u
#define EVENTS                  0x01111110u
#define PLACES                  32u

#define BUFFERS                 4u                              /* (a divisor of PLACES) */
#define GUARD                   0x4000u                         /* (left between them) */
#define MEMORY_AT               0x4000000u                      /* in the loader's low memory, past what the sound has */
#define MEMORY                  0x4000000u
#define KEEP_HEAD               4096u
#define STRIDE(width)           (((width) * 10 / 8 + 15) & ~15u)

#define GAIN_UNITY              0x20u
#define MARGIN                  8u                              /* a frame's lines less the exposure's, at the least */
#define LINES_LEAST             4u
#define SLOWEST                 4u                              /* a frame is at most so many times its mode's own length */
#define IDLE_MS                 1000u
#define SENSOR_IS_LATE          2u                              /* frames until an exposure asked for is one's */

static uint32_t level, mode_usual = ~0u, mode_n;
static bool part_up, sensor_up, clocks_up, lens_up, broken;
static volatile bool flowing, leaving;
static uint32_t top_found[6];                   /* (of TOP, the bus's selector and divider and then the sensor's clock: see clocks_on()) */
static const uint32_t bus_clock[2] = { 0x104c, 0x1848 };
#define TOP_CHANGED(i)          ((i) < 2 ? bus_clock[i] : cam->clock[(i) - 2])

/* in the order they come up; the voltage first, then on: 0.4 V and 6.25 mV a step (BUCK2), 0.6 V and 25 mV (12.5 mV: LDO1 to 5).
 * One without a register is a pin that lets one in. */
struct supply { const char *name; uint8_t reg, on, volts_reg, volts; uint32_t pin; };

static struct camera {
	const char *name, *file, *chip;
	struct i2c_gpio sensor_bus, lens_bus;
	uint8_t address;                /* the sensor's */
	bool no_lens;                   /* it has no motor, or one this driver does not reach */
	uint16_t begins;                /* what its 0x0100 is given to begin; 0: the front one's way (sensor_start()) */
	uint32_t reset, clock_pin;
	uint16_t clock[4];              /* of TOP: the selector, the divider, the gate, and what holds it in a test mode */
	uint16_t request;               /* of CLOCKS: the receiver's clock */
	uint16_t phy, writer, input;    /* of PHYS, WRITERS and SYSTEM (what comes to the writer: INPUT_IS there) */
	uint8_t input_is, receiver, reset_bit;
	bool three_wires;               /* C-PHY */
	bool either;                    /* a PHY for trios too, told that it has lanes (else as the reset leaves it) */
	uint32_t interrupt, gain_most, digital_unity, usual;    /* usual: its mode without cam_mode= */
	struct supply supplies[12];

	bool there, attached;
	const void *tab;
	uint64_t tab_size;
	const struct ctab_mode *modes;
	const uint8_t *tab_power, *tab_tables;
} cameras[] = { {
	.name = "front", .file = "camera-s5k3j1.tab", .chip = "S5K3J1",
	.sensor_bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x00, 2), .sda = EXYNOS_PIN(PINS_PERIC0, 0x00, 3) },
	.lens_bus = { .scl = EXYNOS_PIN(PINS_PERIC1, 0x60, 0), .sda = EXYNOS_PIN(PINS_PERIC1, 0x60, 1) },
	.address = 0x10, .reset = EXYNOS_PIN(PINS_CMGP, 0x160, 0), .clock_pin = EXYNOS_PIN(PINS_PERIC1, 0x0a0, 1),
	.clock = { 0x101c, 0x1818, 0x2020, 0x3008 }, .request = 0x3064,
	.phy = 0x2b00, .writer = 0x2000, .input = 0x418, .input_is = 1, .receiver = RECEIVER1, .reset_bit = 3,
	.interrupt = 32 + 189, .gain_most = 0x200, .digital_unity = 0x1000,
	.supplies = {
		{ "BUCK2", 0x0d, 0xc0, 0x0e, 0x90, 0 }, { "LDO16", 0x2d, 0x80, 0x2d, 0x58, 0 }, { "LDO15", 0x2c, 0x80, 0x2c, 0x5e, 0 },
		{ "LDO6", 0x23, 0x80, 0x23, 0x30, 0 }, { "LDO5", 0x22, 0x80, 0x22, 0x24, 0 },
	},
}, {
	.name = "back", .file = "camera-s5khm1.tab", .chip = "S5KHM1",
	.sensor_bus = { .scl = EXYNOS_PIN(PINS_PERIC1, 0x00, 2), .sda = EXYNOS_PIN(PINS_PERIC1, 0x00, 3) },
	.lens_bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x00, 0), .sda = EXYNOS_PIN(PINS_PERIC0, 0x00, 1) },
	.address = 0x10, .begins = 0x0100, .reset = EXYNOS_PIN(PINS_CMGP, 0x2c0, 0), .clock_pin = EXYNOS_PIN(PINS_PERIC1, 0x0a0, 0),
	.clock = { 0x1018, 0x1814, 0x201c, 0x3004 }, .request = 0x3070,
	.phy = 0x2300, .writer = 0x3000, .input = 0x41c, .input_is = 4, .receiver = RECEIVER4, .reset_bit = 2, .three_wires = true,
	.interrupt = 32 + 190, .gain_most = 0x600, .digital_unity = 0x0100, .usual = 1,
	.supplies = {
		{ "BUCK2", 0x0d, 0xc0, 0x0e, 0x90, 0 }, { "LDO7", 0x24, 0x80, 0x24, 0x30, 0 },
		{ "the 2.8 V", 0, 0, 0, 0, EXYNOS_PIN(PINS_CMGP, 0x000, 0) }, { "LDO1", 0x1e, 0x80, 0x1e, 0x24, 0 },
		{ "the core's", 0, 0, 0, 0, EXYNOS_PIN(PINS_PERIC1, 0x0e0, 6) }, { "LDO14", 0x2b, 0x80, 0x2b, 0x6c, 0 },
		{ "LDO10", 0x27, 0x80, 0x27, 0x30, 0 },
	},
}, {
	.name = "wide", .file = "camera-s5k2l3.tab", .chip = "S5K2L3",
	.sensor_bus = { .scl = EXYNOS_PIN(PINS_CMGP, 0x1c0, 0), .sda = EXYNOS_PIN(PINS_CMGP, 0x1e0, 0) },
	.address = 0x10, .no_lens = true, .begins = 0x0103, .reset = EXYNOS_PIN(PINS_CMGP, 0x420, 0), .clock_pin = EXYNOS_PIN(PINS_PERIC1, 0x0a0, 3),
	.clock = { 0x1024, 0x1820, 0x2028, 0x3010 }, .request = 0x3060,
	.phy = 0x1300, .writer = 0x1000, .input = 0x414, .input_is = 0, .receiver = RECEIVER0, .reset_bit = 0, .three_wires = true,
	.interrupt = 32 + 188, .gain_most = 0x200, .digital_unity = 0x0100, .usual = 1,
	.supplies = {
		{ "BUCK2", 0x0d, 0xc0, 0x0e, 0x90, 0 }, { "LDO13", 0x2a, 0x80, 0x2a, 0x5e, 0 }, { "LDO3", 0x20, 0x80, 0x20, 0x22, 0 },
		{ "LDO8", 0x25, 0x80, 0x25, 0x30, 0 }, { "LDO11", 0x28, 0x80, 0x28, 0x3e, 0 },
	},
}, {
	.name = "zoom", .file = "camera-s5k3m5.tab", .chip = "S5K3M5",
	.sensor_bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x00, 2), .sda = EXYNOS_PIN(PINS_PERIC0, 0x00, 3) },
	.address = 0x2d, .no_lens = true, .begins = 0x0100, .reset = EXYNOS_PIN(PINS_CMGP, 0x400, 0), .clock_pin = EXYNOS_PIN(PINS_PERIC1, 0x0a0, 0),
	.clock = { 0x1018, 0x1814, 0x201c, 0x3004 }, .request = 0x3068,
	.phy = 0x1b00, .writer = 0x4000, .input = 0x420, .input_is = 2, .receiver = RECEIVER2, .reset_bit = 1, .either = true,
	.interrupt = 32 + 191, .gain_most = 0x200, .digital_unity = 0x0100, .usual = 1,
	.supplies = {
		{ "BUCK2", 0x0d, 0xc0, 0x0e, 0x90, 0 }, { "the core's", 0, 0, 0, 0, EXYNOS_PIN(PINS_PERIC1, 0x0e0, 6) },
		{ "the 2.8 V", 0, 0, 0, 0, EXYNOS_PIN(PINS_CMGP, 0x020, 0) }, { "LDO4", 0x21, 0x80, 0x21, 0x24, 0 },
		{ "LDO7", 0x24, 0x80, 0x24, 0x30, 0 }, { "LDO18", 0x2f, 0x80, 0x2f, 0x6c, 0 }, { "LDO6", 0x23, 0x80, 0x23, 0x30, 0 },
		{ "LDO10", 0x27, 0x80, 0x27, 0x30, 0 }, { "LDO12", 0x29, 0x80, 0x29, 0x58, 0 },
	},
} };
#define CAMERAS                 (sizeof(cameras) / sizeof(cameras[0]))
#define SUPPLIES                12u
static struct camera *cam = &cameras[0];        /* the one at work; changed by the thread, between two sessions */
#define HEAD_OF(c)              ((const struct ctab_head *)(c)->tab)
#define MODES(c)                (HEAD_OF(c)->modes)
#define RECEIVER                (cam->receiver)

static uint32_t memory_physical, keep_after;    /* keep_after: where the largest mode's frames end */
static vm_offset_t memory;

static LCK_GRP_DECLARE(camera_group, "hakios camera");
static LCK_MTX_DECLARE(lock, &camera_group);
static struct { uint32_t lines, gain, frame_lines, focus; bool exposure, lens; } ask;
static struct settings { uint32_t lines, gain, frame_lines; } now, was[SENSOR_IS_LATE + 1];
static struct { uint64_t sequence, time; uint32_t buffer; struct settings with; } newest;
static uint32_t focus = HAKIOS_CAMERA_NO_FOCUS;
static uint64_t given, last_read;
static uint32_t overtaken;                      /* frames written over while they were read */
static volatile bool open_now, wanted, streaming;
static volatile uint32_t mode_asked;            /* 1 + the mode to change to, and the camera << 8 */
static int doorbell;

/* what the interrupt leaves for the thread */
static uint32_t looking;
static volatile uint32_t ended, ended_place, wrong, wrong_events;
static volatile uint64_t ended_at;

/* ---- the sensor's I2C ------------------------------------------------------------------------------------------- */

static bool
transfer(struct i2c_gpio *bus, uint8_t address, const uint8_t *bytes, unsigned count, uint8_t *answer, unsigned answers)
{
	bool ok;

	if (!i2c_gpio_take(bus)) {
		return false;
	}
	i2c_gpio_start(bus);
	ok = i2c_gpio_write(bus, (uint8_t)(address << 1));
	for (unsigned i = 0; ok && i < count; i++) {
		ok = i2c_gpio_write(bus, bytes[i]);
	}
	if (ok && answers != 0) {
		i2c_gpio_start(bus);
		ok = i2c_gpio_write(bus, (uint8_t)(address << 1 | 1));
		for (unsigned i = 0; ok && i < answers; i++) {
			answer[i] = i2c_gpio_read(bus, i + 1 < answers);
		}
	}
	i2c_gpio_stop(bus);
	i2c_gpio_give_back(bus);
	return ok;
}

static bool
reg_put(uint16_t reg, uint16_t value, unsigned size)
{
	const uint8_t bytes[4] = { (uint8_t)(reg >> 8), (uint8_t)reg, (uint8_t)(size == 2 ? value >> 8 : value), (uint8_t)value };

	return transfer(&cam->sensor_bus, cam->address, bytes, 2 + size, NULL, 0);
}

static bool
reg_get(uint16_t reg, uint16_t *value)
{
	const uint8_t at[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };
	uint8_t answer[2];

	if (!transfer(&cam->sensor_bus, cam->address, at, sizeof(at), answer, sizeof(answer))) {
		return false;
	}
	*value = (uint16_t)(answer[0] << 8 | answer[1]);
	return true;
}

/* One of the sensor's tables written; NAME with the mode's number after it, if there is one (~0: none). */
static bool
table(const char *name, uint32_t mode)
{
	static uint8_t bytes[2 + 2 * 200];
	char full[9];
	uint32_t count;
	const struct ctab_entry *e;

	snprintf(full, sizeof(full), mode == ~0u ? "%s" : "%s%u", name, mode);
	if ((e = ctab_named(cam->tab_tables + 4, (const uint8_t *)cam->tab + cam->tab_size, *(const uint32_t *)cam->tab_tables, full, &count)) == NULL) {
		hakios_say("camera: no table %s for the sensor\n", full);
		return false;
	}
	hakios_wait_ms(3, false);
	for (uint32_t i = 0; i < count; ) {
		const uint16_t reg = e[i].address;
		unsigned n = 2;

		bytes[0] = (uint8_t)(reg >> 8);
		bytes[1] = (uint8_t)reg;
		do {
			if (e[i].data_bytes == 2) {
				bytes[n++] = (uint8_t)(e[i].data >> 8);
			}
			bytes[n++] = (uint8_t)e[i].data;
			i++;
		} while (i < count && e[i - 1].operation == CTAB_BURST && e[i].operation == CTAB_BURST && e[i].address == reg &&
		    e[i - 1].delay_us == 0 && n + 2 <= sizeof(bytes));
		if (!transfer(&cam->sensor_bus, cam->address, bytes, n, NULL, 0)) {
			hakios_say("camera: the sensor does not take register %04x (%s, %u of %u)\n", reg, full, i, count);
			return false;
		}
		if (e[i - 1].delay_us != 0) {
			hakios_wait_ms(e[i - 1].delay_us / 1000 + 1, false);
		}
	}
	return true;
}

/* ---- power and clocks ------------------------------------------------------------------------------------------- */

/* What the 3 V ones are made from is on all the time, as Android has it: a sensor whose supplies come up behind it a moment
 * before they are used answers, and sends nothing (seen on an S20). */
#define BASE_SUPPLY             0x0f
#define BASE_VOLTS              0x10
static uint32_t supplies_on;                    /* those switched on here */

static bool
supplies_up(void)
{
	for (unsigned i = 0; i < SUPPLIES; i++) {
		const struct supply *s = &cam->supplies[i];
		uint8_t is;

		if (s->name == NULL) {
			break;
		}
		if (s->reg == 0) {
			exynos_pin_set_field(s->pin, BANK_PULL, 0);
			exynos_pin_drive(s->pin, true);
			supplies_on |= 1u << i;
			continue;
		}
		if (!hakios_s2mpb02_read(s->reg, &is)) {
			return false;
		}
		if ((is & s->on) != s->on) {
			supplies_on |= 1u << i;
		}
		if ((s->volts_reg != 0 && !hakios_s2mpb02_change(s->volts_reg, s->volts_reg == s->reg ? (uint8_t)~s->on : 0xff, s->volts)) ||
		    !hakios_s2mpb02_change(s->reg, s->on, s->on)) {
			hakios_say("camera: the supply %s does not come on (%02x)\n", s->name, is);
			return false;
		}
	}
	hakios_wait_ms(1, false);
	return true;
}

static void
supplies_down(void)
{
	for (unsigned i = SUPPLIES; i-- > 0; ) {
		const struct supply *s = &cam->supplies[i];

		if ((supplies_on >> i & 1) == 0) {
			continue;
		}
		if (s->reg == 0) {
			exynos_pin_drive(s->pin, false);
			supplies_on &= ~(1u << i);
		} else if (hakios_s2mpb02_change(s->reg, s->on, 0)) {
			supplies_on &= ~(1u << i);
		}
	}
}

/* the FIELD of a clock's selector or divider made VALUE, and settled */
static bool
clock_field(uint32_t at, uint32_t field, uint32_t value)
{
	wr(block[TOP] + at, (rd(block[TOP] + at) & ~field) | value);
	for (unsigned waited = 0; (rd(block[TOP] + at) >> 16 & 1) != 0; waited++) {
		if (waited >= 1000) {
			hakios_say("camera: the clock at %04x does not settle\n", at);
			return false;
		}
		spin_us(1);
	}
	return true;
}

/* The part's bus from half of PLL_SHARED4, if that runs (Android's choice with a camera on), and the sensor's 26 MHz. */
static bool
clocks_on(void)
{
	for (unsigned i = 0; i < 6; i++) {
		top_found[i] = rd(block[TOP] + TOP_CHANGED(i));
	}
	clocks_up = true;
	/*
	 * The bus the writers go through: 666 MHz, PLL_SHARED4's half, as Android has it, or where that PLL stands still the 533 MHz of
	 * PLL_SHARED0's quarter, whole. Undivided is what matters: at the firmware's sixth of it, 89 MHz, every frame is dropped.
	 */
	if ((rd(block[TOP] + 0x28c) >> 29 & 1) == 0) {
		if (!clock_field(0x104c, 3, 2) || !clock_field(0x1848, 0xf, 0)) {
			return false;
		}
	} else if (!clock_field(0x104c, 3, 1) || !clock_field(0x1848, 0xf, 0)) {
		return false;
	}
	if (!clock_field(cam->clock[0], 1, 0) || !clock_field(cam->clock[1], 0x1f, 0)) {
		return false;
	}
	wr(block[TOP] + cam->clock[3], (rd(block[TOP] + cam->clock[3]) & ~7u) | 6);
	wr(block[TOP] + cam->clock[2], (rd(block[TOP] + cam->clock[2]) & ~(1u << 20)) | 1u << 21);
	exynos_pin_set_field(cam->clock_pin, BANK_PULL, 0);
	exynos_pin_set_field(cam->clock_pin, BANK_DRIVE, 0);
	exynos_pin_function(cam->clock_pin, 2);
	hakios_wait_ms(9, false);
	return true;
}

static void
clocks_back(void)
{
	for (unsigned i = 6; clocks_up && i-- > 0; ) {
		wr(block[TOP] + TOP_CHANGED(i), top_found[i]);
	}
	clocks_up = false;
}

static bool
sensor_power(void)
{
	exynos_pin_set_field(cam->reset, BANK_PULL, 0);
	exynos_pin_drive(cam->reset, false);
	sensor_up = true;
	if (!supplies_up()) {
		return false;
	}
	exynos_pin_function(cam->sensor_bus.scl, PIN_INPUT);
	exynos_pin_function(cam->sensor_bus.sda, PIN_INPUT);
	hakios_wait_ms(10, false);
	exynos_pin_drive(cam->reset, true);
	return clocks_on();
}

static void
sensor_down(void)
{
	if (!sensor_up) {
		return;
	}
	exynos_pin_drive(cam->clock_pin, false);
	clocks_back();
	exynos_pin_drive(cam->reset, false);
	supplies_down();
	sensor_up = false;
}

/* ---- the receiver --------------------------------------------------------------------------------------------------- */

/*
 * The PHYs' own two supplies, 0.85 V and 1.8 V: LDO 5 and 6 of the second power chip (S2MPS22), off as the phone starts. Without
 * them the bus answers a PHY's registers with an error, and the one after that with nothing, ever. On: the lower voltage first;
 * off: last.
 */
static bool
phy_supply(uint32_t which, bool on)
{
	uint32_t value = 0;

	if (!hakios_exynos_power_read(which, &value)) {
		return false;
	}
	value = (value & 0xff & ~EXYNOS_POWER_LDO_ON) | (on ? EXYNOS_POWER_LDO_ON : 0);
	if (!hakios_exynos_power_write(which, value)) {
		return false;
	}
	spin_us(200);
	return true;
}

static bool
phy_power(bool on)
{
	return on ? phy_supply(EXYNOS_POWER_SUB_LDO5, true) && phy_supply(EXYNOS_POWER_SUB_LDO6, true) :
	    phy_supply(EXYNOS_POWER_SUB_LDO6, false) && phy_supply(EXYNOS_POWER_SUB_LDO5, false);
}

static bool
part_power(void)
{
	const uint16_t requests[] = { 0x3058, cam->request, 0x3078, 0x307c };   /* its bus, the receiver, the writers, the block they go through */
	const vm_offset_t clocks = block[CLOCKS];

	if (!hakios_exynos_part_on(PART, PART_ACCESS)) {
		hakios_say("camera: the receiver's part of the chip does not come under power\n");
		return false;
	}
	part_up = true;
	for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
		wr(clocks + requests[i], (rd(clocks + requests[i]) & ~7u) | 2);
	}
	if (!phy_power(true)) {
		hakios_say("camera: the PHYs' supplies do not come on\n");
		return false;
	}
	wr(PHY_LET, rd(PHY_LET) | 1);
	/* the two SysMMUs before memory: addresses go through them as they are, which is all that is done here */
	for (unsigned i = MMU0; i <= MMU1; i++) {
		if (rd(block[i] + 0x34) >> 28 != 7 || (rd(block[i]) & 3) != 0) {
			hakios_say("camera: SysMMU %u is not what is known here (%x, %x)\n", i - MMU0, rd(block[i] + 0x34), rd(block[i]));
			return false;
		}
	}
	return true;
}

static void
part_down(void)
{
	if (part_up) {
		wr(PHY_LET, rd(PHY_LET) & ~1u);
		if (!leaving && !phy_power(false)) {            /* (the power chip is not asked on the run's way out) */
			hakios_say("camera: the PHYs' supplies stay on\n");
		}
		if (!hakios_exynos_part_off(PART)) {
			hakios_say("camera: the receiver's part of the chip keeps its power\n");
		}
		part_up = false;
	}
}

/* four lanes at 1807 Mbit/s and their clock; SETTLE is the mode's */
static void
phy_set(uint32_t settle)
{
	const vm_offset_t bias = block[PHYS] + 0x1000, clock = block[PHYS] + cam->phy;

	for (unsigned lane = 0; lane <= 4; lane++) {
		wr(clock + lane * 0x100, 0);
	}
	spin_us(200);
	wr(bias + 0x00, 0x10);
	wr(bias + 0x04, 0x110);
	wr(bias + 0x08, 0x3223);
	wr(clock + 0x04, 0x1450);
	wr(clock + 0x08, 0x8);
	wr(clock + 0x10, 0x2);
	wr(clock + 0x14, 0x8680);
	wr(clock + 0x18, 0x4000);
	wr(clock + 0x30, 0x301);
	wr(clock, 1);
	for (vm_offset_t lane = clock + 0x100; lane <= clock + 0x400; lane += 0x100) {
		wr(lane + 0x04, 0x1450);
		wr(lane + 0x10, 0x2);
		wr(lane - 0x100 + 0x10, rd(lane - 0x100 + 0x10) | 3u << 8);     /* (the skew of the one before it) */
		wr(lane + 0x14, 0x8680);
		wr(lane + 0x18, 0x4000);
		if (cam->either && lane < clock + 0x400) {
			wr(lane + 0x08, 0x8);
			wr(lane + 0x24, 0x40);
		}
		wr(lane + 0x30, (rd(lane + 0x30) & ~0x1ffu) | settle);
		wr(lane + 0x34, 3);
		wr(lane + 0x40, rd(lane + 0x40) | 1);
		wr(lane + 0x50, 0x81a);
		wr(lane, 1);
	}
	spin_us(200);
}

/* three trios, which carry their clock themselves (as the S20's main camera has them, at 2639 or 2964 Mbit/s) */
static void
phy_set_three_wires(uint32_t settle)
{
	static const struct { uint16_t at, is; } settings[] = {
		{ 0x04, 0x1450 }, { 0x08, 0x9 }, { 0x0c, 0x82c8 }, { 0x10, 0x1 }, { 0x14, 0x8680 }, { 0x18, 0x4000 }, { 0x1c, 0x200 },
		{ 0x20, 0x638 }, { 0x24, 0x40 }, { 0x34, 0x32 }, { 0x64, 0x1503 }, { 0x68, 0x33 },
	};
	const vm_offset_t bias = block[PHYS] + 0x1000, trios = block[PHYS] + cam->phy + 0x100;

	for (unsigned i = 0; i < 3; i++) {
		wr(trios + i * 0x100, 0);
	}
	spin_us(200);
	wr(bias + 0x00, 0x10);
	wr(bias + 0x04, 0x110);
	wr(bias + 0x08, 0x3223);
	wr(bias + 0x10, 0x40);
	for (vm_offset_t trio = trios; trio < trios + 0x300; trio += 0x100) {
		for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
			wr(trio + settings[i].at, settings[i].is);
		}
		wr(trio + 0x30, (rd(trio + 0x30) & ~0x1ffu) | settle);
		wr(trio + 0x40, rd(trio + 0x40) & ~1u);
		wr(trio, 1);
	}
	spin_us(200);
}

static bool
receiver_set(const struct ctab_mode *m)
{
	const vm_offset_t r = block[RECEIVER], phy_reset = block[SYSTEM] + 0x500;

	wr(r + 0x04, rd(r + 0x04) | 1u << 1);
	for (unsigned waited = 0; (rd(r + 0x04) >> 1 & 1) != 0; waited += 10) {
		if (waited >= 1000) {
			hakios_say("camera: the receiver does not come out of its reset\n");
			return false;
		}
		spin_us(10);
	}
	wr(phy_reset, rd(phy_reset) & ~(1u << cam->reset_bit));
	if (cam->three_wires) {
		phy_set_three_wires(m->settle);
	} else {
		phy_set(m->settle);
	}
	wr(phy_reset, rd(phy_reset) | 1u << cam->reset_bit);
	wr(r + 0x04, (rd(r + 0x04) & ~(7u << 13 | 3u << 10 | 3u << 8 | 1u << 21 | 3u)) | 2u << 10 |
	    (cam->three_wires ? 1u << 21 | 2u << 8 : 2u << 13 | 3u << 8));  /* channels; the trios, or the skew and the lanes */
	wr(r + 0x08, rd(r + 0x08) | 1u << 4);
	wr(r + 0x704, (rd(r + 0x704) & ~0x1fu) | 0xfu << 1);
	wr(r + 0x40, m->data_type << 2 | 2u << 12);                     /* channel 0: the picture; 1: the focus pixels' rows, which nobody writes */
	wr(r + 0x44, m->height << 16 | m->width);
	wr(r + 0x50, 1u << 16 | m->data_type << 2 | 2u << 12);
	wr(r + 0x54, (m->height / 4) << 16 | m->width);
	wr(r + 0x600, rd(r + 0x600) & ~(1u << 31));
	wr(r + 0x690, rd(r + 0x690) | 1u << 23);
	wr(r + 0x0c, 0xf);
	wr(r + 0x704, rd(r + 0x704) | 1);
	wr(r + 0x10, 0x00fff07f);
	wr(r + 0x18, 0x7f);
	wr(r + 0x04, rd(r + 0x04) | 1);
	hakios_wait_ms(2, false);
	return true;
}

/* ---- the writer --------------------------------------------------------------------------------------------------------- */

static uint32_t frame_bytes(const struct ctab_mode *m) { return STRIDE(m->width) * m->height; }
static uint32_t buffer_at(const struct ctab_mode *m, uint32_t b) { return b * ((frame_bytes(m) + 2 * GUARD - 1) & ~(GUARD - 1)); }

/*
 * What the writer has done since the last look: from its interrupt, and from the thread if none comes. A frame's beginning
 * is taken back as soon as it is seen, so one that is there together with an end is the next frame's: then the writer is
 * at the place after the one that is done.
 */
static void
look(void)
{
	const boolean_t were_on = ml_set_interrupts_enabled(FALSE);

	while (__atomic_exchange_n(&looking, 1, __ATOMIC_ACQUIRE) != 0) {
		__builtin_arm_yield();
	}
	if (flowing) {
		const uint32_t events = rd(WRITER_EVENTS);

		if ((events & EVENT_ENDS) != 0) {
			uint32_t place = rd(WRITER_NOW) >> 2 & (PLACES - 1);

			if ((events & EVENT_BEGINS) != 0) {
				place = (place + PLACES - 1) & (PLACES - 1);
			} else if ((rd(WRITER_EVENTS) & EVENT_BEGINS) != 0) {   /* (it began just now) */
				place = ((rd(WRITER_NOW) >> 2) + PLACES - 1) & (PLACES - 1);
			}
			ended_place = place;
			ended_at = mach_absolute_time();
			ended++;
		}
		if ((events & EVENT_WRONG) != 0) {
			wrong++;
			wrong_events |= events & EVENT_WRONG;
		}
		wr(WRITER_EVENTS, events & EVENTS);
	}
	__atomic_store_n(&looking, 0, __ATOMIC_RELEASE);
	ml_set_interrupts_enabled(were_on);
}

static void
writer_rings(__unused void *context, __unused uint32_t intid)
{
	const uint32_t before = ended;

	look();
	if (ended != before) {
		thread_wakeup((event_t)&ended);
	}
}

static bool
writer_set(const struct ctab_mode *m)
{
	const vm_offset_t all = block[WRITERS];

	if ((rd(WRITER_CONTROL) & 1) != 0 || (rd(WRITER_NOW) & 1) != 0) {
		hakios_say("camera: the writer is at work already\n");
		return false;
	}
	hakios_cache_flush(memory, memory + MEMORY);            /* (nothing of ours is to be written over a frame) */
	wr(block[SYSTEM] + cam->input, cam->input_is);
	wr(all + 0x08, rd(all + 0x08) | 1u << 1);
	wr(WRITER_STOP, rd(WRITER_STOP) & ~1u);
	wr(WRITER_INPUT, rd(WRITER_INPUT) & ~1u);
	wr(WRITER_BITS, rd(WRITER_BITS) & ~3u);
	wr(WRITER_FORMAT, (rd(WRITER_FORMAT) & ~0x7fu) | 7);
	wr(WRITER + 0x08, 0);
	wr(WRITER + 0x0c, 0);
	wr(WRITER_LINE, m->width);
	for (uint32_t i = 0; i < PLACES; i++) {
		wr(WRITER_PLACES + 4 * i, memory_physical + buffer_at(m, i % BUFFERS));
	}
	wr(WRITER_PLACES_USED, ~0u);
	wr(all + 0x24, 0x00804640);                             /* (its pattern's shape; the pattern itself stays off) */
	wr(all + 0x28, m->height << 16 | m->width);
	wr(all + 0x20, 0x400fffff);
	wr(WRITER_EVENTS, EVENTS);
	ended = wrong = wrong_events = 0;
	flowing = true;
	wr(WRITER_ASKS, EVENTS);
	if (!cam->attached) {
		cam->attached = gic_v3_spi_attach(cam->interrupt, false, writer_rings, NULL) == KERN_SUCCESS;
	}
	wr(WRITER_CONTROL, 3);
	return true;
}

/* No more is written to memory after this. */
static void
writer_stop(void)
{
	if (!flowing) {
		return;
	}
	wr(WRITER_ASKS, 0);
	flowing = false;
	hakios_barrier();
	while (__atomic_load_n(&looking, __ATOMIC_ACQUIRE) != 0 && !leaving) {
		__builtin_arm_yield();
	}
	wr(WRITER_CONTROL, 0);
	wr(WRITER_STOP, rd(WRITER_STOP) | 1);
	for (unsigned waited = 0; (rd(WRITER_EVENTS) & EVENT_STOPPED) == 0 || (rd(WRITER_NOW) & 1) != 0; waited++) {
		if (waited >= 100) {
			hakios_say("camera: the writer does not say it has stopped (%x, %x)\n", rd(WRITER_EVENTS), rd(WRITER_NOW));
			break;
		}
		spin_us(1000);
	}
	wr(WRITER_EVENTS, EVENTS);
}

/* ---- the lens ------------------------------------------------------------------------------------------------------------- */

static bool
lens_put(uint8_t reg, uint8_t value)
{
	const uint8_t bytes[2] = { reg, value };

	return transfer(&cam->lens_bus, LENS_ADDRESS, bytes, sizeof(bytes), NULL, 0);
}

/* to TO, 0 (the furthest) to 1023; its own steps are twice as coarse */
static bool
lens_to(uint32_t to)
{
	const uint32_t step = (to > 1023 ? 1023 : to) / 2;

	return lens_put(0x00, (uint8_t)(step >> 1)) && lens_put(0x01, (uint8_t)(step << 7));
}

static void
lens_start(void)
{
	if (cam->no_lens) {
		return;
	}
	exynos_pin_function(cam->lens_bus.scl, PIN_INPUT);
	exynos_pin_function(cam->lens_bus.sda, PIN_INPUT);
	if (!lens_put(0x02, 0x40)) {
		hakios_say("camera: the lens's motor does not answer: no focus\n");
		return;
	}
	hakios_wait_ms(1, false);
	lens_up = lens_to(500);
	hakios_wait_ms(2, false);
	lens_up = lens_up && lens_put(0x02, 0x00);
	focus = lens_up ? 500 : HAKIOS_CAMERA_NO_FOCUS;
}

/* (let down in steps: it is heard otherwise) */
static void
lens_stop(void)
{
	if (lens_up) {
		(void)lens_to(200);
		hakios_wait_ms(30, false);
		(void)lens_to(0);
		hakios_wait_ms(30, false);
		(void)lens_put(0x02, 0x20);
		lens_up = false;
	}
	focus = HAKIOS_CAMERA_NO_FOCUS;
}

/* ---- frames ---------------------------------------------------------------------------------------------------------------- */

static uint64_t
ms_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static uint32_t
usual_of(const struct camera *c)
{
	return MIN(mode_usual == ~0u ? c->usual : mode_usual, MODES(c) - 1);
}

/* what is asked for made what the sensor takes; no frame length: the shortest that holds the exposure */
static void
limits(const struct ctab_mode *m, struct settings *s)
{
	const uint32_t most = m->frame_length * SLOWEST;

	s->gain = s->gain < GAIN_UNITY ? GAIN_UNITY : s->gain > cam->gain_most ? cam->gain_most : s->gain;
	s->lines = s->lines < LINES_LEAST ? LINES_LEAST : s->lines > most - MARGIN ? most - MARGIN : s->lines;
	if (s->frame_lines == 0) {
		s->frame_lines = s->lines + MARGIN;
	}
	s->frame_lines = s->frame_lines < m->frame_length ? m->frame_length : s->frame_lines > most ? most : s->frame_lines;
	s->lines = s->lines > s->frame_lines - MARGIN ? s->frame_lines - MARGIN : s->lines;
}

static bool
settings_put(const struct settings *s)
{
	const bool held = reg_put(0x0104, 1, 1);
	const bool ok = held && reg_put(0x0340, (uint16_t)s->frame_lines, 2) && reg_put(0x0202, (uint16_t)s->lines, 2) && reg_put(0x0204, (uint16_t)s->gain, 2);

	return reg_put(0x0104, 0, 1) && ok;
}

static bool
sensor_known(void)
{
	const struct ctab_head *h = HEAD_OF(cam);
	uint16_t id = 0;

	if (!reg_get((uint16_t)h->id_address, &id) || id == 0 || (id & h->id_mask) != h->id) {
		hakios_say("camera: the %s sensor %s (%04x)\n", cam->name, id == 0 ? "does not answer" : "is another one", id);
		return false;
	}
	return true;
}

/*
 * The sensor given its tables and started: Samsung's order (sensor_3j1_cis_mode_change(), _stream_on(); that it gives the frames'
 * beat and waits for nobody is 0x0a70 and 0x0a72, for the back one a table of its own, after its link's). The exposure goes in with the mode. After the start it has to wait for a frame (publish()): registers held back, 0x0104, in the
 * moment after 0x0100, and this sensor says that it streams and never makes one.
 */
static bool
sensor_start(void)
{
	return sensor_known() && table("init", ~0u) && table("res", mode_n) &&
	       reg_put(0x0118, 0, 1) && reg_put(0xfcfc, 0x4000, 2) && reg_put(0x0702, 0, 1) && reg_put(0x0704, 0, 1) &&
	       reg_put(0x0340, (uint16_t)now.frame_lines, 2) && reg_put(0x0202, (uint16_t)now.lines, 2) &&
	       reg_put(0x0204, (uint16_t)now.gain, 2) && reg_put(0x020e, (uint16_t)cam->digital_unity, 2) &&
	       table("link", mode_n) && reg_put(0x0104, 0, 1) && (hakios_wait_ms(8, false), true) &&
	       (cam->begins != 0 ? reg_put(0x021e, 0, 2) && reg_put(0x0100, cam->begins, 2) :
	       reg_put(0x0a70, 0x0001, 2) && reg_put(0x0a72, 0x0100, 2) && reg_put(0x0100, 1, 1) && reg_put(0x021e, 0, 1));
}

static void
all_down(void)
{
	if (sensor_up && flowing) {
		(void)reg_put(0x0100, 0, 1);
	}
	writer_stop();
	if (part_up) {
		wr(block[RECEIVER] + 0x04, rd(block[RECEIVER] + 0x04) & ~1u);
		wr(block[SYSTEM] + 0x500, rd(block[SYSTEM] + 0x500) & ~(1u << cam->reset_bit));
	}
	sensor_down();
	part_down();
}

/* The newest frame of those that ended since the last time, for the readers; and what they asked for since. */
static void
publish(const struct ctab_mode *m, uint32_t frames)
{
	bool exposure = false, lens = false;
	uint32_t to = 0;

	lck_mtx_lock(&lock);
	for (uint32_t i = 0; i < frames && i <= SENSOR_IS_LATE; i++) {
		for (unsigned k = 0; k < SENSOR_IS_LATE; k++) {
			was[k] = was[k + 1];
		}
		was[SENSOR_IS_LATE] = now;
	}
	newest.sequence += frames;
	newest.buffer = ended_place % BUFFERS;
	newest.time = ended_at;
	newest.with = was[0];
	if (ask.exposure) {
		ask.exposure = false;
		now = (struct settings){ ask.lines, ask.gain, ask.frame_lines };
		limits(m, &now);
		exposure = true;
	}
	if (ask.lens && lens_up) {
		lens = ask.focus != focus;
		to = ask.focus;
	}
	ask.lens = false;
	lck_mtx_unlock(&lock);
	wakeup(&newest);
	if (exposure && !settings_put(&now)) {
		hakios_say("camera: the sensor does not take an exposure (%u lines, gain %u)\n", now.lines, now.gain);
	}
	if (lens && lens_to(to)) {
		focus = to;
	}
}

/* Everything up, frames until nobody reads any more, everything down. False: none came. */
static bool
session(void)
{
	const struct ctab_mode *m = &cam->modes[mode_n];
	const uint64_t began = ms_now();
	uint64_t first = 0;
	uint32_t seen = 0, waited = 0;
	bool up;

	lck_mtx_lock(&lock);
	now = (struct settings){ ask.lines, ask.gain, ask.frame_lines };
	limits(m, &now);
	for (unsigned k = 0; k <= SENSOR_IS_LATE; k++) {
		was[k] = now;
	}
	ask.exposure = false;
	bzero(&newest, sizeof(newest));
	given = 0;
	overtaken = 0;
	lck_mtx_unlock(&lock);

	up = part_power() && sensor_power() && writer_set(m) && receiver_set(m);
	if (up && !sensor_start()) {            /* (once more, from its supplies on) */
		sensor_down();
		hakios_wait_ms(20, false);
		up = sensor_power() && sensor_start();
	}
	if (up) {
		lck_mtx_lock(&lock);
		streaming = true;
		last_read = ms_now();
		lck_mtx_unlock(&lock);
		lens_start();
	}
	while (up && !leaving && open_now && mode_asked == 0 && ms_now() - last_read <= IDLE_MS && waited < 20) {
		uint32_t frames;

		assert_wait_timeout((event_t)&ended, THREAD_UNINT, 100, NSEC_PER_MSEC);
		if (ended != seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
		look();                                 /* (if the interrupt did not come) */
		if ((frames = ended - seen) == 0) {
			waited++;
			continue;
		}
		seen += frames;
		waited = 0;
		if (first == 0) {
			first = ms_now();
			last_read = first;
			hakios_say("camera: %s, %ux%u: the first frame after %u ms\n", cam->name, m->width, m->height, (uint32_t)(first - began));
		}
		publish(m, frames);
	}
	if (up && seen == 0) {
		const vm_offset_t r = block[RECEIVER];

		hakios_say("camera: %s: NO FRAMES: receiver %x, events %x %x %x, frames %u, lanes %x; writer %x, now %x, error %x\n", cam->name, rd(r + 0x04),
		    rd(r + 0x14), rd(r + 0x24), rd(r + 0x2c), rd(r + 0x500), rd(r + 0x700), rd(WRITER_EVENTS), rd(WRITER_NOW), rd(WRITER_ERROR));
	}
	lens_stop();
	lck_mtx_lock(&lock);
	streaming = wanted = false;
	lck_mtx_unlock(&lock);
	wakeup(&newest);
	all_down();
	hakios_say("camera: %s: %u frames in %u ms, %u with something wrong (%x), %u written over as they were read; %s\n", cam->name, seen,
	    first != 0 ? (uint32_t)(ms_now() - first) : 0, wrong, wrong_events, overtaken, !open_now ? "closed" : mode_asked != 0 ? "another" : "at rest");
	return seen != 0;
}

/* ---- which there are ---- */

/* kern.hakios.cameras: the sensors that answered, a bit each, as in the frames' header (Camera.app's buttons: inject_camera_app.c) */
static uint32_t
present(void)
{
	uint32_t v = 0;

	for (unsigned i = 0; i < CAMERAS; i++) {
		v |= (uint32_t)cameras[i].there << i;
	}
	return v;
}

static int
sysctl_cameras SYSCTL_HANDLER_ARGS
{
	uint32_t v = present();

	(void)oidp, (void)arg1, (void)arg2;
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, cameras, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0, sysctl_cameras, "I",
    "the cameras that answer: 1 the front one, 2 the main one, 4 the wide one, 8 the zoom one");

/* ---- the device ------------------------------------------------------------------------------------------------------------ */

static int
camera_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	open_now = true;
	return broken ? EIO : 0;
}

/* (the last close) */
static int
camera_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	open_now = false;
	return 0;
}

static int
camera_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f = { .magic = HAKIOS_CAMERA_MAGIC, .header_bytes = sizeof(f) };
	const uint64_t since = ms_now();
	const struct ctab_mode *m;
	vm_offset_t at;
	int error;

	lck_mtx_lock(&lock);
	while (!streaming || newest.sequence <= given) {
		struct timespec wait = { 0, 100 * NSEC_PER_MSEC };

		last_read = ms_now();
		if (broken || ms_now() - since > 5000) {
			lck_mtx_unlock(&lock);
			return broken ? EIO : EAGAIN;
		}
		if (!streaming && !wanted) {
			wanted = true;
			wakeup(&doorbell);
		}
		error = msleep(&newest, &lock, PZERO | PCATCH, "hakios-camera", &wait);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&lock);
			return error;
		}
	}
	m = &cam->modes[mode_n];
	given = newest.sequence;
	last_read = ms_now();
	at = memory + buffer_at(m, newest.buffer);
	f.width = m->width;
	f.height = m->height;
	f.stride = STRIDE(m->width);
	f.format = 1;
	f.bayer = 1;
	f.black = 64;
	f.sequence = newest.sequence;
	f.time = newest.time;
	f.exposure_lines = newest.with.lines;
	f.line_ns = (uint32_t)(m->line_length * 1000000000ull / m->pixel_clock);
	f.gain = newest.with.gain;
	f.gain_unity = GAIN_UNITY;
	f.gain_max = cam->gain_most;
	f.frame_lines = newest.with.frame_lines;
	f.frame_lines_min = m->frame_length;
	f.frame_lines_max = m->frame_length * SLOWEST;
	f.margin = MARGIN;
	f.focus = focus;
	f.sensor = (uint32_t)(cam - cameras);
	f.darwin_front = cameras[0].there ? 0 : HAKIOS_CAMERA_NONE;
	f.darwin_back = cameras[1].there ? 1 : 0;               /* (the front one too, on a phone whose back one does not answer) */
	f.present = (uint8_t)present();
	strlcpy(f.chip, cam->chip, sizeof(f.chip));
	lck_mtx_unlock(&lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		const uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes(m), (uint64_t)uio_resid(uio));

		hakios_cache_invalidate(at, at + n);
		error = uiomove((caddr_t)at, (int)n, uio);
		if (newest.sequence >= f.sequence + BUFFERS - 1) {
			overtaken++;
		}
	}
	return error;
}

/* HAKIOS_CAMERA_KEEP: a picture for the host, which the loader hands over: at the end of the camera's memory, if no frame is that large */
static int
keep(const struct hakios_camera_command *c, struct uio *uio)
{
	/* (board/camera.c's struct cam_header: width, height, stride, format, bayer, frames, a frame's bytes, from Darwin) */
	const uint32_t head[8] = { c->a, c->b, c->c, c->d, c->d == 1 ? 1 : 0, 1, c->bytes, 2 };
	const uint64_t want = round_page(KEEP_HEAD + (uint64_t)c->bytes);
	const vm_offset_t at = memory + MEMORY - want;
	int error;

	if (c->bytes == 0 || c->d < 1 || c->d > 3 || (uint64_t)c->c * c->b > (uint64_t)c->bytes * 2) {
		return EINVAL;
	}
	if (want > MEMORY - keep_after) {
		return ENOSPC;
	}
	bzero((void *)at, KEEP_HEAD);
	if ((error = uiomove((caddr_t)(at + KEEP_HEAD), (int)MIN((uint64_t)c->bytes, (uint64_t)uio_resid(uio)), uio)) != 0) {
		return error;
	}
	memcpy((void *)at, "RWCAM001", 8);
	memcpy((void *)(at + 8), head, sizeof(head));
	strlcpy((char *)at + 8 + sizeof(head), "Darwin", 16);
	hakios_cache_clean(at, at + want);
	loader_recording[0] = memory_physical + MEMORY - want;
	loader_recording[1] = want;
	loader_recording[2] = at;
	hakios_say("camera: a picture for the host: %ux%u, format %u\n", c->a, c->b, c->d);
	return 0;
}

static int
camera_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;
	}
	switch (c.command) {
	case HAKIOS_CAMERA_KEEP:
		return keep(&c, uio);
	case HAKIOS_CAMERA_EXPOSURE:
		lck_mtx_lock(&lock);
		ask.lines = c.a;
		ask.gain = c.b;
		ask.frame_lines = c.c;
		ask.exposure = true;
		lck_mtx_unlock(&lock);
		return 0;
	case HAKIOS_CAMERA_FOCUS:
		lck_mtx_lock(&lock);
		ask.focus = c.a;
		ask.lens = true;
		lck_mtx_unlock(&lock);
		return 0;
	case HAKIOS_CAMERA_SENSOR:
		if (c.a >= CAMERAS || !cameras[c.a].there) {
			return EINVAL;
		}
		c.b = c.b == ~0u ? usual_of(&cameras[c.a]) : c.b;
		if (c.b >= MODES(&cameras[c.a])) {
			return EINVAL;
		}
		lck_mtx_lock(&lock);
		mode_asked = &cameras[c.a] != cam || c.b != mode_n ? 1 + c.b + (c.a << 8) : 0;
		lck_mtx_unlock(&lock);
		wakeup(&doorbell);
		return 0;
	default:
		return EINVAL;
	}
}

static const struct cdevsw camera_cdevsw = {
	.d_open = camera_open, .d_close = camera_close, .d_read = camera_read, .d_write = camera_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* the camera at work is C, in its mode N, with an exposure to begin with (the lock is held, or nobody else is there yet) */
static void
change_to(struct camera *c, uint32_t n)
{
	if (c != cam || ask.lines == 0) {
		ask.lines = c->modes[n].frame_length / 2;
		ask.gain = 2 * GAIN_UNITY;
		ask.frame_lines = 0;
		ask.lens = false;
	}
	cam = c;
	mode_n = n;
}

/* its tables, out of the small image */
static bool
tables_of(struct camera *c)
{
	if ((c->tab = hakios_image_file("fw", c->file, &c->tab_size, NULL)) == NULL ||
	    !ctab_parse(c->tab, c->tab_size, &c->modes, &c->tab_power, &c->tab_tables)) {
		hakios_say("camera: no %s in fw/ of the small image: none of the %s sensor's tables\n", c->file, c->name);
		return false;
	}
	for (uint32_t i = 0; i < MODES(c); i++) {
		if (buffer_at(&c->modes[i], BUFFERS) > MEMORY) {
			hakios_say("camera: the %s one's mode %u does not fit its memory\n", c->name, i);
			return false;
		}
		keep_after = MAX(keep_after, buffer_at(&c->modes[i], BUFFERS));
	}
	return true;
}

static bool
start(void)
{
	uint64_t low = 0;
	bool any = false;

	for (unsigned i = 0; i < BLOCKS; i++) {
		if ((block[i] = ml_io_map(blocks[i].at, blocks[i].size)) == 0) {
			return false;
		}
	}
	for (unsigned i = CAMERAS; i-- > 0; ) {
		if ((cameras[i].there = tables_of(&cameras[i]))) {
			change_to(&cameras[i], usual_of(&cameras[i]));
			any = true;
		}
	}
	if (!any || level < 5) {
		return any;
	}
	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0 || low + MEMORY_AT + MEMORY > 1ull << 32 ||
	    (memory = io_map((vm_map_offset_t)low + MEMORY_AT, MEMORY, VM_WIMG_DEFAULT, VM_PROT_READ | VM_PROT_WRITE, false)) == 0) {
		hakios_say("camera: the loader kept no memory below 4 GB (lowdma=): none for frames\n");
		return false;
	}
	memory_physical = (uint32_t)low + MEMORY_AT;
	return true;
}

extern uint32_t hakios_bus_errors(bool let, uint64_t *was);             /* drivers.c */

/*
 * cam=6, or cam=7 beside /dev/hakios-camera: /dev/hakios-camera-try, for finding out what a sensor wants without a start of
 * the phone for each guess. A write is a list of { what, a, b }, done in order; a read gives each one's answer. Root's.
 */
enum { TRY_READ = 1, TRY_WRITE, TRY_WRITE_8, TRY_SUPPLY, TRY_SUPPLY_PUT, TRY_UP, TRY_START, TRY_DOWN, TRY_REGISTER, TRY_REGISTER_PUT,
	TRY_WAIT, TRY_TABLE, TRY_SETTINGS, TRY_LINES, TRY_POWER, TRY_POWER_PUT, TRY_MODE, TRY_PIECE, TRY_CAMERA };
struct try { uint32_t what, a, b; };
static struct try tries[128];
static uint32_t try_answers[128], tried;

static uint32_t
try_one(const struct try *t)
{
	const struct ctab_mode *m = &cam->modes[mode_n];
	uint32_t v = 0, some = 0, all = 0xffff;
	uint16_t s = 0;
	uint8_t byte = 0;

	switch (t->what) {
	case TRY_READ:          return reg_get((uint16_t)t->a, &s) ? s : ~0u;
	case TRY_WRITE:         return reg_put((uint16_t)t->a, (uint16_t)t->b, 2);
	case TRY_WRITE_8:       return reg_put((uint16_t)t->a, (uint16_t)t->b, 1);
	case TRY_SUPPLY:        return hakios_s2mpb02_read((uint8_t)t->a, &byte) ? byte : ~0u;
	case TRY_SUPPLY_PUT:    return hakios_s2mpb02_change((uint8_t)t->a, 0xff, (uint8_t)t->b);
	case TRY_UP:            return part_power() && sensor_power() && (t->a != 0 || (writer_set(m) && receiver_set(m)));
	case TRY_PIECE:         return t->a == 0 ? writer_set(m) : t->a == 1 ? receiver_set(m) : t->a == 2 ? sensor_known() : clocks_on();
	case TRY_START:         return sensor_start();
	case TRY_DOWN:          all_down(); return 1;
	case TRY_REGISTER:      return t->a < BLOCKS && t->b < blocks[t->a].size ? rd(block[t->a] + t->b) : ~0u;
	case TRY_REGISTER_PUT:
		if (t->a >> 16 < BLOCKS && (t->a & 0xffff) < blocks[t->a >> 16].size) {
			wr(block[t->a >> 16] + (t->a & 0xffff), t->b);
			return 1;
		}
		return 0;
	case TRY_WAIT:          hakios_wait_ms(MIN(t->a, 5000), false); return 1;
	case TRY_TABLE:         return table(t->a == 0 ? "init" : t->a == 1 ? "res" : "link", t->a == 0 ? ~0u : mode_n);
	case TRY_SETTINGS:      return settings_put(&now);
	case TRY_LINES:
		for (unsigned i = 0; i < 1000; i++) {
			v = rd(block[RECEIVER] + 0x700);
			some |= v;
			all &= v;
			spin_us(20);
		}
		return all << 16 | (some & 0xffff);
	case TRY_POWER:         return hakios_exynos_power_read(t->a, &v) ? v : ~0u;
	case TRY_POWER_PUT:     return hakios_exynos_power_write(t->a, t->b);
	case TRY_MODE:
	case TRY_CAMERA:
		if (t->what == TRY_CAMERA && (t->a >= CAMERAS || cameras[t->a].tab == NULL || sensor_up || part_up)) {
			return ~0u;
		}
		ask.lines = 0;
		change_to(t->what == TRY_CAMERA ? &cameras[t->a] : cam, t->what == TRY_MODE && t->a < MODES(cam) ? t->a : 0);
		now = (struct settings){ ask.lines, ask.gain, ask.frame_lines };
		limits(&cam->modes[mode_n], &now);
		return now.frame_lines;
	default:                return ~0u;
	}
}

static int
camera_open_try(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
try_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	const uint32_t n = (uint32_t)(uio_resid(uio) / (user_ssize_t)sizeof(tries[0]));
	int error;

	if (n == 0 || n > sizeof(tries) / sizeof(tries[0])) {
		return EINVAL;
	}
	if (streaming || wanted) {
		return EBUSY;
	}
	if ((error = uiomove((caddr_t)tries, (int)(n * sizeof(tries[0])), uio)) != 0) {
		return error;
	}
	(void)hakios_bus_errors(true, NULL);
	for (tried = 0; tried < n; tried++) {
		uint64_t was = 0;
		uint32_t errors;

		try_answers[tried] = try_one(&tries[tried]);
		if ((errors = hakios_bus_errors(true, &was)) != 0) {
			hakios_say("camera: try %u (%u %x %x): %u errors of the bus\n", tried, tries[tried].what, tries[tried].a, tries[tried].b, errors);
			tried++;
			break;
		}
	}
	(void)hakios_bus_errors(false, NULL);
	return 0;
}

static int
try_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return uiomove((caddr_t)try_answers, (int)MIN((user_ssize_t)(tried * sizeof(try_answers[0])), uio_resid(uio)), uio);
}

static const struct cdevsw try_cdevsw = {
	.d_open = camera_open_try, .d_close = camera_open_try, .d_read = try_read, .d_write = try_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
camera_thread(__unused void *argument, __unused wait_result_t result)
{
	struct camera *first = NULL;
	unsigned failed = 0;
	int major;

	if (!start()) {
		return;
	}
	for (uint8_t reg = 0x0b; reg < 0x34; reg += 8) {
		uint8_t v[8] = { 0 };

		for (unsigned i = 0; i < 8; i++) {
			(void)hakios_s2mpb02_read((uint8_t)(reg + i), &v[i]);
		}
		hakios_say("camera: supply chip %02x as found: %02x %02x %02x %02x %02x %02x %02x %02x\n", reg, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
	}
	if (level < 2) {
		return;
	}
	if (!hakios_s2mpb02_change(BASE_SUPPLY, 0xc0, 0xc0)) {
		hakios_say("camera: the buck-boost does not come on\n");
	}
	hakios_wait_ms(50, false);
	for (unsigned i = CAMERAS; i-- > 0; ) {
		if (cameras[i].there) {
			change_to(&cameras[i], usual_of(&cameras[i]));
			cam->there = sensor_power() && sensor_known();
			sensor_down();
			hakios_say("camera: the %s sensor %s\n", cam->name, cam->there ? "answers" : "is NOT there: no such camera");
			first = cam->there ? cam : first;
		}
	}
	if (level == 6 && first == NULL) {
		first = cam;                    /* (to find out why, with /dev/hakios-camera-try) */
	}
	if (first == NULL || level < 5) {
		return;
	}
	change_to(first, usual_of(first));
	if (level >= 6) {
		if ((major = cdevsw_add(-1, &try_cdevsw)) >= 0) {
			(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-camera-try");
		}
		if (level == 6) {
			return;
		}
	}
	if ((major = cdevsw_add(-1, &camera_cdevsw)) < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") == NULL) {
		hakios_say("camera: /dev/hakios-camera cannot be made\n");
		return;
	}
	while (!leaving) {
		lck_mtx_lock(&lock);
		while (!wanted && mode_asked == 0) {
			(void)msleep(&doorbell, &lock, PZERO, "hakios-camera-rests", NULL);
		}
		if (mode_asked != 0) {
			change_to(&cameras[(mode_asked - 1) >> 8], (mode_asked - 1) & 0xff);
			mode_asked = 0;
			failed = 0;
		}
		lck_mtx_unlock(&lock);
		if (!wanted || !open_now) {
			wanted = false;
			continue;
		}
		if (session()) {
			failed = 0;
		} else if (++failed == 3 && cam - cameras > 1 && cameras[1].there) {
			hakios_say("camera: no frames of the %s one, three times: the main one instead\n", cam->name);
			cam->there = false;
			change_to(&cameras[1], usual_of(&cameras[1]));
			failed = 0;
		} else if (failed == 3) {
			hakios_say("camera: no frames, three times: off for the rest of the run\n");
			broken = true;
			wakeup(&newest);
			return;
		}
	}
}

void
hakios_exynos_camera_init(void)
{
	const struct hakios_board *board = hakios_board();
	thread_t thread;

	if (!PE_parse_boot_argn("cam", &level, sizeof(level)) || level == 0 || board == NULL || strcmp(board->name, "c2s") != 0 ||
	    !exynos_pins_map()) {
		return;
	}
	(void)PE_parse_boot_argn("cam_mode", &mode_usual, sizeof(mode_usual));
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios camera");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c), interrupts off and one processor: nothing written to memory any more, the sensor dark. */
void
hakios_exynos_camera_quiesce(void)
{
	leaving = true;
	looking = 0;
	if (part_up && flowing) {
		writer_stop();
	}
	if (sensor_up) {
		exynos_pin_drive(cam->reset, false);
		sensor_down();
	}
	part_down();
}
