/*
 * The PCI Express port of an Exynos 990 its Wi-Fi chip is on ("pcie0" of the device tree): Synopsys' DesignWare root port
 * with Samsung's registers around it and Samsung's PHY.
 *
 *   ELBI   0x133b0000     Samsung's side of the controller: resets, the link's state, interrupts
 *   DBI    0x133f0000     the root port's own configuration space, with Synopsys' registers from 0x700
 *   PCS    0x133d0000     the PHY's digital half
 *   PMA    0x133e0000     its analogue half: 48 values for what the lanes share, 80 for the lane
 *   IA     0x13390000     a sequencer that resets the lane's clock recovery by itself when the link leaves its sleep
 *   SYSREG 0x13021044     which lane is whose
 *
 * The order of things and every number are what Samsung's Linux driver does on this phone (pcie-exynos-host-v0.c and
 * pcie-exynos9830-v0-cal.c, a Broadcom device behind it); the code is not theirs. The rest is the DesignWare port as
 * everywhere: the PCI registers, and an address translator of which two windows are used (the device's configuration
 * space, and its memory at the address it has for the processor too).
 *
 * The link is held at its first speed (2.5 GT/s, the device tree's max-link-speed), and goes to sleep by itself when
 * nothing is said (exynos_pcie_rest(), once the device's firmware runs): L1, and below it L1.1 and L1.2, where even the
 * clock between the two stands still. Either end asks for it back with CLKREQ#.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/systm.h>

#define HAKIOS_MMIO_SYNC
#include "exynos_pcie.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "exynos_pins.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);

#define INTID                   (32 + 314)      /* (the device tree's interrupts = <0 314 4>) */

#define ELBI_AT                 0x133b0000u
#define PMA_AT                  0x133e0000u
#define PCS_AT                  0x133d0000u
#define DBI_AT                  0x133f0000u
#define IA_AT                   0x13390000u
#define SYSREG_AT               0x13021000u
#define CMU_AT                  0x13000000u     /* CMU_HSI1 */
#define PMU_AT                  0x15860000u
#define CONFIG_AT               0x11ffe000u     /* the window the device's configuration space is seen in */

/* ELBI */
#define PULSE                   0x000           /* what happened, cleared by writing it back */
#define PULSE_LINES             0x55u           /* the device's four interrupt lines */
#define PULSE_LINK_DOWN         (1u << 30)
#define LEVEL                   0x004
#define SPECIAL                 0x008
#define PULSE_ENABLE            0x00c
#define LEVEL_ENABLE            0x010
#define SPECIAL_ENABLE          0x014
#define SOFT_WAKE               0x018
#define LTSSM_ENABLE            0x02c
#define TOE_PULSE_ENABLE        0x034
#define TOE_LEVEL_ENABLE        0x038
#define LINK_STATE              0x074           /* 0-4: 0x11 is L0; 0xd to 0x14: there is a link */
#define EXIT_L1_MODE            0x0f4
#define LINK_DOWN_RESET         0x1b8
#define CORE_RESET              0x1d0
#define HISTORY                 0x274
#define PCS_RESET               0x288
#define PHY_RESET               0x28c
#define MAC_RESET               0x290
#define HISTORY_SMALL           0x2bc
#define HISTORY_MANY            0x2c0
#define CLOCK_GATING            0x2c8
#define L12_ERROR               0x2f0

/* DBI: the PCI registers, the express capability at 0x70, Synopsys' own */
#define PORT_LINK_CONTROL       0x710
#define WIDTH_AND_SPEED         0x80c
#define MISC_CONTROL            0x8bc           /* 0: what is read-only may be written */
#define WINDOW                  0x900
#define AUX_CLOCK               0xb40
#define L1_SUBSTATES            0xb44

#define SYSREG_PHY              0x44
#define SYSREG_LANE             0x50

#define PIN_CLOCK_REQUEST       EXYNOS_PIN(PINS_HSI1, 0x00, 0)  /* gpf0-0 */
#define PIN_RESET               EXYNOS_PIN(PINS_HSI1, 0x00, 1)  /* gpf0-1, low: held in reset */

static vm_offset_t elbi, pma, pcs, dbi, ia, sysreg, cmu, pmu, config_window;
static bool link;
static void (*line_function)(void *context);
static void *line_context;

static const uint8_t phy_shared[48] = {
	0x01, 0xe1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0c, 0x71, 0x45, 0x65, 0x24, 0x33, 0x18, 0xe3, 0xfc,
	0xd8, 0x05, 0xe6, 0x80, 0x00, 0x00, 0x00, 0x00, 0x60, 0x11, 0x00, 0xa0, 0x05, 0x04, 0x18, 0x88,
	0xc0, 0xff, 0x9b, 0x52, 0x22, 0x30, 0x4f, 0xdc, 0x40, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x00, 0x80,
};
static const uint8_t phy_lane[80] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xc0, 0xff, 0xff, 0x3f, 0x8c, 0xc8, 0x02, 0x01, 0x88, 0x80,
	0x06, 0x90, 0x6c, 0x66, 0x09, 0x61, 0x42, 0x44, 0xc6, 0x50, 0x0a, 0x33, 0x58, 0xe7, 0x20, 0x22,
	0x80, 0x38, 0x05, 0x85, 0x00, 0x00, 0x00, 0x7e, 0x00, 0x00, 0x55, 0x15, 0xac, 0xaa, 0x3e, 0x00,
	0x00, 0x00, 0x20, 0x3f, 0x00, 0x03, 0x40, 0x00, 0x10, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x85, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
};
/* the sequencer's program, from 0x100: wait until the lane's receiver is calibrated, reset its clock recovery */
static const uint32_t recovery_program[] = {
	0x50000004, 0xffff, 0x20930014, 0xa, 0x40030044, 0x1, 0x50000004, 0x20, 0x209101ec, 0x20, 0x400200d0, 0xc0,
	0x400200d0, 0x80, 0x400200d0, 0x0, 0x100101ec, 0x20, 0x70000004, 0x10, 0x40030010, 0x1000b, 0x80000000, 0x0,
};

/* the port's clocks: seven gates and five requests in CMU_HSI1 */
static const struct { uint16_t at; const char *name; } clock_gate[] = {
	{ 0x2000, "PHY reference" }, { 0x2024, "DBI" }, { 0x2028, "PMA" }, { 0x202c, "master" }, { 0x2030, "sub-control" },
	{ 0x2034, "PCS" }, { 0x2038, "slave" },
};
static const struct { uint16_t at; const char *name; } clock_request[] = {
	{ 0x3000, "reference" }, { 0x303c, "APB" }, { 0x3040, "DBI" }, { 0x3044, "master" }, { 0x3048, "PCS" }, { 0x304c, "PHY" },
};
#define COUNT(a)                (sizeof(a) / sizeof((a)[0]))

static bool
map(void)
{
	if (config_window != 0) {
		return true;
	}
	elbi = ml_io_map(ELBI_AT, 0x1000);
	pma = ml_io_map(PMA_AT, 0x1000);
	pcs = ml_io_map(PCS_AT, 0x1000);
	dbi = ml_io_map(DBI_AT, 0x1000);
	ia = ml_io_map(IA_AT, 0x1000);
	sysreg = ml_io_map(SYSREG_AT, 0x1000);
	cmu = ml_io_map(CMU_AT, 0x4000);
	pmu = ml_io_map(PMU_AT, 0x1000);
	config_window = ml_io_map(CONFIG_AT, 0x1000);
	return elbi && pma && pcs && dbi && ia && sysreg && cmu && pmu && config_window && exynos_pins_map();
}

static void
change(vm_offset_t at, uint32_t clear, uint32_t set)
{
	wr(at, (rd(at) & ~clear) | set);
}

void
exynos_pcie_survey(void)
{
	if (!map()) {
		hakios_say("pcie: no room to map its registers\n");
		return;
	}
	for (unsigned i = 0; i < COUNT(clock_gate); i++) {
		hakios_say("pcie: clock gate %04x %#010x %s\n", clock_gate[i].at, rd(cmu + clock_gate[i].at), clock_gate[i].name);
	}
	for (unsigned i = 0; i < COUNT(clock_request); i++) {
		hakios_say("pcie: clock request %04x %#010x %s\n", clock_request[i].at, rd(cmu + clock_request[i].at),
		    clock_request[i].name);
	}
	hakios_say("pcie: clock choice: bus %#x %#x, pcie %#x %#x; PHY power %#x; lane %#x %#x\n", rd(cmu + 0x600), rd(cmu + 0x604),
	    rd(cmu + 0x620), rd(cmu + 0x624), rd(pmu + 0x718), rd(sysreg + SYSREG_PHY), rd(sysreg + SYSREG_LANE));
	hakios_say("pcie: pins: functions %#x, levels %#x, pulls %#x, drive %#x\n", rd(PIN_BANK(PIN_RESET) + BANK_FUNCTION),
	    rd(PIN_BANK(PIN_RESET) + BANK_LEVEL), rd(PIN_BANK(PIN_RESET) + BANK_PULL), rd(PIN_BANK(PIN_RESET) + BANK_DRIVE));
}

static void
reset_pin(bool held)
{
	vm_offset_t level = PIN_BANK(PIN_RESET) + BANK_LEVEL;

	wr(level, (rd(level) & ~(1u << PIN_OF(PIN_RESET))) | (held ? 0 : 1u << PIN_OF(PIN_RESET)));
	exynos_pin_function(PIN_RESET, PIN_OUTPUT);
}

/* On by hand: the gate open whatever the clock's user asks for, and the request made whatever it says. */
static void
clocks_on(void)
{
	for (unsigned i = 0; i < COUNT(clock_gate); i++) {
		change(cmu + clock_gate[i].at, 0, 3u << 20);
	}
	for (unsigned i = 0; i < COUNT(clock_request); i++) {
		change(cmu + clock_request[i].at, 1, 1u << 1 | 1u << 2);
	}
}

static void
pulse(unsigned reset, unsigned settle_us)
{
	wr(elbi + reset, 1);
	spin_us(10);
	wr(elbi + reset, 0);
	spin_us(10);
	wr(elbi + reset, 1);
	spin_us(settle_us);
}

static void
phy_start(void)
{
	change(sysreg + SYSREG_PHY, 0, 1u << 1);
	change(sysreg + SYSREG_LANE, 0xfcu | 1u << 1, 3u << 2);
	change(sysreg + SYSREG_LANE, 0, 1u << 12);
	pulse(PCS_RESET, 10);
	for (unsigned i = 0; i < sizeof(phy_shared); i++) {
		wr(pma + i * 4, phy_shared[i]);
	}
	for (unsigned i = 0; i < sizeof(phy_lane); i++) {
		wr(pma + (0x30 + i) * 4, phy_lane[i]);
	}
	wr(pcs + 0xf8, 0x70);
	wr(pcs + 0x100, 0x87);
	wr(pcs + 0x104, 0x50);
	change(pcs + 0xc, 1u << 1, 1u << 4);
	pulse(MAC_RESET, 10);
	pulse(PHY_RESET, 100);
	change(pcs + 0xd0, 0, 3u << 6);                 /* the lane's clock recovery */
	spin_us(20);
	change(pcs + 0xd0, 3u << 6, 2u << 6);
	change(pcs + 0xd0, 3u << 6, 0);

	wr(elbi + TOE_PULSE_ENABLE, 0x10);
	wr(ia + 0x30, ELBI_AT);
	wr(ia + 0x34, PMA_AT);
	wr(ia + 0x38, PCS_AT);
	wr(ia + 0x3c, IA_AT);
	wr(ia + 0x10, 0xb);
	wr(ia + 0x40, 0x2ffff);
	for (unsigned i = 0; i < COUNT(recovery_program); i++) {
		wr(ia + 0x100 + i * 4, recovery_program[i]);
	}
	wr(ia, 1);
	change(elbi + SOFT_WAKE, 1u << 1, 0);
}

static void
root_port_setup(void)
{
	wr(dbi + MISC_CONTROL, 1);
	change(dbi + PORT_LINK_CONTROL, 0x3f0000, 0x10000);             /* one lane */
	change(dbi + WIDTH_AND_SPEED, 0x1f00, 0x100);
	wr(dbi + 0x10, 0);                                              /* no memory of its own */
	wr(dbi + 0x14, 0);
	change(dbi + 0x3c, 0xff00, 0x100);
	change(dbi + 0x18, 0xffffff, 0x00ff0100);                       /* bus 0, and behind it 1 */
	/* what is passed on to the device: the window, and nothing "prefetchable" */
	wr(dbi + 0x20, 0x11f01100);
	wr(dbi + 0x24, 0x0000fff0);
	change(dbi + 0x04, 0xffff, 0x107);
	change(dbi + 0x08, 0xffff0000, 0x06040000);                     /* a bridge */
	change(dbi + WIDTH_AND_SPEED, 0, 1u << 17);

	wr(dbi + 0x00, 0xecec144d);
	change(dbi + 0x70 + 0x0c, 0x383ffu, 6u << 15 | 1u << 4 | 2);     /* the link can: one lane, gen 2, L1 in 64 us */
	wr(dbi + AUX_CLOCK, 26);
	wr(dbi + L1_SUBSTATES, 0xea);
	wr(dbi + 0x40 + 4, 0);
	change(dbi + 0x70 + 0x10, 3, 1u << 5);
	change(dbi + 0x70 + 0x30, 0xf, 1);                              /* gen 1 is what is asked for */
}

static void
window(unsigned number, uint32_t from, uint32_t last, uint32_t to, uint32_t type)
{
	wr(dbi + WINDOW, number);
	wr(dbi + WINDOW + 0x0c, from);
	wr(dbi + WINDOW + 0x10, 0);
	wr(dbi + WINDOW + 0x14, last);
	wr(dbi + WINDOW + 0x18, to);
	wr(dbi + WINDOW + 0x1c, 0);
	wr(dbi + WINDOW + 0x04, type);
	wr(dbi + WINDOW + 0x08, 1u << 31);
	(void)rd(dbi + WINDOW + 0x08);
}

static bool
link_state_is_up(void)
{
	uint32_t state = rd(elbi + LINK_STATE) & 0x1f;

	return state >= 0x0d && state <= 0x14;
}

static bool
link_try(void)
{
	change(pcs + 0xec, 0, 1u << 3);                 /* (the port's own registers answer without a signal on the lane) */
	wr(elbi + CORE_RESET, 0);
	spin_us(20);
	wr(elbi + CORE_RESET, 1);
	reset_pin(false);
	sleep_ms(20);
	change(elbi + EXIT_L1_MODE, 0, 1u << 0 | 1u << 4);
	wr(elbi + LINK_DOWN_RESET, 1u << 1);
	change(elbi + CLOCK_GATING, 0xfff, 0);
	phy_start();
	root_port_setup();
	change(pcs + 0xec, 1u << 3, 0);
	wr(elbi + LTSSM_ENABLE, 1);
	for (unsigned i = 0; i < 1000; i++) {
		if (link_state_is_up()) {
			return true;
		}
		sleep_us(100);
	}
	return false;
}

bool
exynos_pcie_start(void)
{
	if (!map()) {
		hakios_say("pcie: no room to map its registers\n");
		return false;
	}
	hakios_say("pcie: the clocks\n");
	clocks_on();
	reset_pin(true);
	exynos_pin_function(PIN_CLOCK_REQUEST, 2);
	exynos_pin_set_field(PIN_CLOCK_REQUEST, BANK_PULL, 3);
	exynos_pin_set_field(PIN_CLOCK_REQUEST, BANK_DRIVE, 3);
	hakios_say("pcie: the PHY's power\n");
	change(pmu + 0x718, 0, 1);
	change(sysreg + SYSREG_LANE, 0, 1u << 12);
	hakios_say("pcie: the PHY\n");
	change(pcs + 0x100, 1u << 6, 0);
	change(pcs + 0x104, 1u << 7, 0);
	wr(pma + 0x80, 0xc0);
	wr(pma + 0x15c, 0x7e);
	hakios_say("pcie: the port\n");
	wr(elbi + HISTORY, 0);
	wr(elbi + HISTORY, 3);
	wr(elbi + HISTORY_SMALL, 0x200000);
	wr(elbi + HISTORY_MANY, 0xffffffff);
	for (unsigned attempt = 1; attempt <= 10; attempt++) {
		if (link_try()) {
			wr(elbi + PULSE, rd(elbi + PULSE));
			window(1, CONFIG_AT, CONFIG_AT + 0xfff, 1u << 24, 4);
			window(0, EXYNOS_PCIE_MEMORY, EXYNOS_PCIE_MEMORY + EXYNOS_PCIE_MEMORY_SIZE - 1, EXYNOS_PCIE_MEMORY, 0);
			wr(elbi + L12_ERROR, 0);
			link = true;
			hakios_say("pcie: A LINK at try %u: state %#x, speed %u, width %u\n", attempt, rd(elbi + LINK_STATE) & 0x1f,
			    rd(dbi + 0x80) >> 16 & 0xf, rd(dbi + 0x80) >> 20 & 0x3f);
			return true;
		}
		hakios_say("pcie: try %u: no link, state %#x\n", attempt, rd(elbi + LINK_STATE));
		reset_pin(true);
		wr(elbi + LTSSM_ENABLE, 0);
		sleep_ms(10);
	}
	return false;
}

/*
 * LEVEL 0: the link stays awake; 1: L1; 2: its substates too. What the ends can is not asked: they are always the same two.
 * The numbers: 130 us for the supplies to come back (0x69), the port's own clock back in 32 us and the device's in 10,
 * L1.2 only where the device can wait for 160 us (0x40a0).
 */
#define PORT_L1SS_1             0x158
#define PORT_L1SS_2             0x15c
#define PORT_LINK               0x080           /* the link's control, and its state above it */
#define PORT_DEVICE_2           0x098
#define DEVICE_L1SS_1           0x248
#define DEVICE_L1SS_2           0x24c
#define DEVICE_LINK             0x0bc
#define DEVICE_DEVICE_2         0x0d4
#define DEVICE_LTR              0x1b4
#define L1SS_ALL                0xfu
#define WAITS_160US             (0x40a0u << 16)

void
exynos_pcie_rest(unsigned level)
{
	if (!link) {
		return;
	}
	if (level >= 2) {
		exynos_pcie_config_set(DEVICE_L1SS_2, 0x69);
		exynos_pcie_config_set(DEVICE_LTR, 0x10031003);
		exynos_pcie_config_set(DEVICE_DEVICE_2, exynos_pcie_config(DEVICE_DEVICE_2) | 1u << 10);
		wr(dbi + PORT_L1SS_1, (rd(dbi + PORT_L1SS_1) & ~0xe3ffff00u) | 0x20u << 8 | L1SS_ALL | WAITS_160US);
		wr(dbi + PORT_L1SS_2, 0x69);
		wr(dbi + L1_SUBSTATES, 0xea);
		wr(dbi + PORT_DEVICE_2, 1u << 10);
	}
	change(dbi + PORT_LINK, 3, level != 0 ? 1u << 6 | 2 : 0);
	if (level >= 2) {
		exynos_pcie_config_set(DEVICE_L1SS_1, (exynos_pcie_config(DEVICE_L1SS_1) & ~0xe3ffff00u) | 0x0au << 8 | L1SS_ALL |
		    WAITS_160US);
	}
	exynos_pcie_config_set(DEVICE_LINK, (exynos_pcie_config(DEVICE_LINK) & ~3u) | (level != 0 ? 1u << 8 | 1u << 6 | 2 : 0));
	hakios_say("pcie: the link may sleep: level %u; the port %#x %#x, the device %#x %#x\n", level, rd(dbi + PORT_LINK),
	    rd(dbi + PORT_L1SS_1), exynos_pcie_config(DEVICE_LINK), exynos_pcie_config(DEVICE_L1SS_1));
}

/* How it is now: 0x11 awake, 0x14 in L1 and below. */
uint32_t
exynos_pcie_state(void)
{
	return link ? rd(elbi + LINK_STATE) : 0;
}

void
exynos_pcie_stop(void)
{
	if (config_window == 0) {
		return;
	}
	link = false;
	wr(elbi + PULSE_ENABLE, 0);
	reset_pin(true);
	wr(elbi + LTSSM_ENABLE, 0);
}

bool
exynos_pcie_up(void)
{
	return link && link_state_is_up();
}

uint32_t
exynos_pcie_config(unsigned reg)
{
	return link ? rd(config_window + (reg & 0xffc)) : 0xffffffffu;
}

void
exynos_pcie_config_set(unsigned reg, uint32_t value)
{
	if (link) {
		wr(config_window + (reg & 0xffc), value);
	}
}

static void
port_interrupt(__unused void *context, __unused uint32_t intid)
{
	uint32_t what = rd(elbi + PULSE);

	wr(elbi + PULSE, what);
	wr(elbi + LEVEL, rd(elbi + LEVEL));
	wr(elbi + SPECIAL, rd(elbi + SPECIAL));
	if (what & PULSE_LINK_DOWN) {
		link = false;
	}
	line_function(line_context);
}

bool
exynos_pcie_interrupt(void (*function)(void *context), void *context)
{
	bool first = line_function == NULL;

	line_context = context;
	line_function = function;
	wr(elbi + TOE_LEVEL_ENABLE, 0);
	wr(elbi + LEVEL_ENABLE, 0);
	wr(elbi + SPECIAL_ENABLE, 0);
	wr(elbi + PULSE, rd(elbi + PULSE));
	wr(elbi + PULSE_ENABLE, PULSE_LINES | PULSE_LINK_DOWN);
	return !first || gic_v3_spi_attach(INTID, false, port_interrupt, NULL) == KERN_SUCCESS;
}

/*
 * What either end of the link has against the other: the errors each has noted (the port's own of the reads it did for the
 * device, the device's of what came back), and the first words of the packet that was the first of them.
 */
void
exynos_pcie_errors(void)
{
	uint32_t at = exynos_pcie_config(0x34) & 0xff, word;

	hakios_say("pcie: the port: command %#x, behind it %#x, link %#x; its errors %#x, %#x, %#x; packet %08x %08x %08x %08x; "
	    "capability %#x, debug %#x %#x\n", rd(dbi + 0x04), rd(dbi + 0x1c), rd(dbi + 0x80), rd(dbi + 0x78), rd(dbi + 0x104),
	    rd(dbi + 0x110), rd(dbi + 0x11c), rd(dbi + 0x120), rd(dbi + 0x124), rd(dbi + 0x128), rd(dbi + 0x100), rd(dbi + 0x728),
	    rd(dbi + 0x72c));
	for (unsigned i = 0; i < 16 && at != 0; i++) {
		word = exynos_pcie_config(at);
		if ((word & 0xff) == 0x10) {
			break;
		}
		at = word >> 8 & 0xff;
	}
	hakios_say("pcie: the device: command %#x, capability at %#x: control and errors %#x, link %#x; %#x, %#x; packet %08x %08x "
	    "%08x %08x\n", exynos_pcie_config(0x04), at, exynos_pcie_config(at + 8), exynos_pcie_config(at + 0x10),
	    exynos_pcie_config(0x104), exynos_pcie_config(0x110), exynos_pcie_config(0x11c), exynos_pcie_config(0x120),
	    exynos_pcie_config(0x124), exynos_pcie_config(0x128));
}

/*
 * The phone's hypervisor (Samsung's, started before us) keeps a table of what each device may touch, and what is behind
 * this port may touch nothing until it is asked: function 0xc6000101 with the guard (its number in the phone's device tree:
 * "hsi1" is the 25th) and in its upper half the stream (1: this port), then where, how much (whole pieces of 64 KB), and
 * whether it may read (1) and write (2). 0 is its yes.
 */
#define HYPERVISOR_MAY_TOUCH    0xc6000101u
#define GUARD_HSI1              24u
#define PIECE                   0x10000u

static uint64_t
hypervisor(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;

	__asm__ volatile ("dsb sy\n hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4) : :
	    "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

bool
exynos_pcie_memory(uint64_t physical, uint64_t size, bool open)
{
	if ((physical | size) & (PIECE - 1)) {
		hakios_say("pcie: %#llx, %#llx: not whole pieces of 64 KB\n", physical, size);
		return false;
	}
	for (uint64_t at = 0; at < size; at += PIECE) {
		uint64_t answer = hypervisor(HYPERVISOR_MAY_TOUCH, 1u << 16 | GUARD_HSI1, physical + at, PIECE, open ? 3 : 0);

		if (answer != 0) {
			hakios_say("pcie: the hypervisor DOES NOT %s %#llx to the port: %#llx\n", open ? "open" : "close", physical + at, answer);
			return false;
		}
	}
	return true;
}
