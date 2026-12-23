/*
 * What the parts of an Exynos 990 phone draw: its power chips (an S2MPS19 and an S2MPS22) measure the current of eight of
 * their supplies each. The rest of the kernel does not need it; it is for finding out where a battery goes. The battery's
 * own meter says that something draws 500 mA from a phone that sleeps, this one says which rail. (Samsung's kernel can read
 * the same meter, under /sys/class/pmic: a phone in a recovery is what to compare with.)
 *
 * Boot-arg rails=SECONDS: a line of each chip's this often. Its registers are facts from Samsung's kernel; the code is ours.
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>

#include "exynos_power.h"
#include "log.h"
#include "time.h"

#define METER_SAMPLES           0               /* the four registers of a meter, from its first */
#define METER_HOW               1
#define METER_PLACE             2               /* bit 7 on; 5-0 which of its words the next register is */
#define METER_WORD              3

#define SAMPLES_2048            0x28    /* (a mean over about two seconds) */
#define HOW_ASK                 0x80u
#define HOW_CALIBRATED          0x40u
#define PLACE_ON                0x80u
#define PLACE_CURRENT           0x00u           /* a byte a channel */
#define PLACE_WHICH             0x20u           /* the supply it measures */
#define CHANNELS                8

/*
 * A supply: its number for the meter (the large ones from 1, the small ones, which hang behind some of the large, from
 * 0x41), the register its voltage is in, and what a step of the meter is.
 */
struct rail { uint8_t number, out; uint16_t step_ua; };
#define SMALL                   0x41
#define L(n, ua)                { SMALL + (n) - 1, 0x46 + (n) - 1, ua }
#define L2(n, ua)               { SMALL + (n) - 1, 0, ua }
#define TURNS                   6
struct chip {
	const char *name;
	uint32_t block, meter;
	struct rail rails[TURNS][CHANNELS];     /* by turns: there are more than channels */
};

static const struct chip chips[] = {
	{ "main", 0x100, 0x1bf, {
		{ { 1, 0x1e, 15625 }, { 2, 0x21, 31250 }, { 3, 0x24, 15625 }, { 5, 0x2a, 15625 }, { 6, 0x2d, 31250 }, { 8, 0x31, 15625 },
		  { 11, 0x38, 15625 }, { 12, 0x3a, 15625 } },
		{ { 4, 0x27, 15625 }, { 7, 0x2f, 15625 }, { 9, 0x33, 15625 }, { 10, 0x35, 15625 } },
		{ L(1, 2344), L(2, 3516), L(3, 6250), L(4, 4688), L(5, 3516), L(6, 1172), L(7, 1172), L(8, 2344) },
		{ L(9, 1172), L(10, 2344), L(11, 1172), L(12, 1172), L(13, 1172), L(14, 1172), L(15, 6250), L(16, 2344) },
		{ L(17, 3516), L(18, 4688), L(19, 1172), L(20, 2344), L(21, 2344), L(22, 1172), L(23, 2344), L(24, 1172) },
		{ L(25, 3516), L(26, 2344), L(27, 3516), L(28, 1172), L(29, 2344) } } },
	{ "second", 0x1100, 0x115e, {
		{ { 1, 0, 31250 }, { 2, 0, 46875 }, { 3, 0, 15625 }, { 4, 0, 15625 } }, { { 0 } },
		{ L2(1, 2344), L2(2, 3516), L2(3, 2344), L2(4, 4688), L2(5, 4688), L2(6, 1172), L2(7, 1172) } } },
};

static uint32_t every;

void hakios_exynos_rails_init(void);
void hakios_exynos_asked(void);                          /* exynos_cores.c */

static void
choose(const struct chip *c, unsigned turn)
{
	(void)hakios_exynos_power_write(c->meter + METER_SAMPLES, SAMPLES_2048);
	(void)hakios_exynos_power_write(c->meter + METER_HOW, HOW_CALIBRATED);
	for (unsigned i = 0; i < CHANNELS; i++) {
		(void)hakios_exynos_power_write(c->meter + METER_PLACE, PLACE_WHICH + i);
		(void)hakios_exynos_power_write(c->meter + METER_WORD, c->rails[turn][i].number);
	}
	(void)hakios_exynos_power_write(c->meter + METER_PLACE, PLACE_ON);
}

static void
look(const struct chip *c, unsigned turn)
{
	char line[230];
	int at = 0;

	line[0] = 0;
	(void)hakios_exynos_power_write(c->meter + METER_HOW, HOW_CALIBRATED | HOW_ASK);
	sleep_ms(3);
	for (unsigned i = 0; i < CHANNELS && c->rails[turn][i].number != 0 && at < (int)sizeof(line) - 40; i++) {
		const struct rail *r = &c->rails[turn][i];
		uint32_t value = 0, out = 0;

		(void)hakios_exynos_power_write(c->meter + METER_PLACE, PLACE_ON | (PLACE_CURRENT + i));
		if (!hakios_exynos_power_read(c->meter + METER_WORD, &value)) {
			hakios_say("rails: the %s chip does not answer\n", c->name);
			return;
		}
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %s%u: %u mA", r->number >= SMALL ? "L" : "",
		    r->number >= SMALL ? r->number - SMALL + 1u : r->number, (value & 0xff) * r->step_ua / 1000);
		if (r->out != 0 && hakios_exynos_power_read(c->block + r->out, &out)) {
			out &= 0xff;
			if (r->number >= SMALL) {               /* (its switch, 7-6, and its voltage in the steps of its kind) */
				at += snprintf(line + at, sizeof(line) - (size_t)at, " (%02x)", out);
			} else {
				at += snprintf(line + at, sizeof(line) - (size_t)at, " at %u mV", r->number < 12 ? 300 + out * 25 / 4 :
				    600 + out * 25 / 2);
			}
		}
	}
	if (at != 0) {
		hakios_say("rails: %s:%s\n", c->name, line);
	}
}

/*
 * Every register of the two chips' regulators, sixteen to a line: to be laid beside what the phone's own system leaves in
 * them. Asked for as a register is (board/exynos_cores.c), with 4.
 */
extern volatile uint32_t hakios_ask_go;                 /* exynos_cores.c */

static void
all_registers(void)
{
	for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
		for (uint32_t row = 0; row < 0x100; row += 16) {
			char line[16 * 2 + 1];

			for (uint32_t i = 0; i < 16; i++) {
				uint32_t value = 0;
				const bool read = hakios_exynos_power_read(chips[c].block + row + i, &value);

				(void)snprintf(line + i * 2, 3, read ? "%02x" : "--", value & 0xff);
			}
			hakios_say("registers: %s %02x: %s\n", chips[c].name, row, line);
		}
	}
}

static void
rails_thread(void *arg __unused, wait_result_t result __unused)
{
	for (unsigned turn = 0;; turn = (turn + 1) % TURNS) {
		for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
			choose(&chips[c], turn);
		}
		for (uint32_t waited = 0; waited < every; waited++) {
			sleep_ms(1000);
			if (hakios_ask_go == 4) {
				hakios_ask_go = 0;
				all_registers();
			}
			hakios_exynos_asked();
		}
		for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
			look(&chips[c], turn);
		}
	}
}

void
hakios_exynos_rails_init(void)
{
	thread_t thread;

	if (PE_parse_boot_argn("rails", &every, sizeof(every)) && every != 0 &&
	    kernel_thread_start(rails_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
