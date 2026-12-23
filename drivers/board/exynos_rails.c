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

#define SAMPLES_4096            0x29u           /* a mean over some 4 s, renewed when asked */
#define HOW_ASK                 0x80u
#define HOW_CALIBRATED          0x40u
#define PLACE_ON                0x80u
#define PLACE_CURRENT           0x00u           /* a byte a channel */
#define PLACE_WHICH             0x20u           /* the supply it measures */
#define CHANNELS                8

struct rail { uint8_t number, out; uint16_t ua_16; const char *name; };          /* its number, where its voltage is, 1/16 mA a step */
struct chip {
	const char *name;
	uint32_t block, meter;
	struct rail rails[2][CHANNELS];         /* by turns: there are more than channels */
};

static const struct chip chips[] = {
	{ "main", 0x100, 0x1bf, {
		{ { 1, 0x1e, 250 }, { 2, 0x21, 500 }, { 3, 0x24, 250 }, { 5, 0x2a, 250 }, { 6, 0x2d, 500 }, { 8, 0x31, 250 }, { 11, 0x38, 250 }, { 12, 0x3a, 250 } },
		{ { 4, 0x27, 250 }, { 7, 0x2f, 250 }, { 9, 0x33, 250 }, { 10, 0x35, 250 }, { 1, 0x1e, 250 }, { 2, 0x21, 500 }, { 3, 0x24, 250 }, { 5, 0x2a, 250 } } } },
	{ "second", 0x1100, 0x115e, {
		{ { 1, 0, 500 }, { 2, 0, 750 }, { 3, 0, 250 }, { 4, 0, 250 } }, { { 1, 0, 500 }, { 2, 0, 750 }, { 3, 0, 250 }, { 4, 0, 250 } } } },
};

static uint32_t every;

void hakios_exynos_rails_init(void);

static void
choose(const struct chip *c, unsigned turn)
{
	(void)hakios_exynos_power_write(c->meter + METER_SAMPLES, SAMPLES_4096);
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
	char line[240];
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
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %u: %u mA", r->number, (value & 0xff) * r->ua_16 / 16);
		if (r->out != 0 && hakios_exynos_power_read(c->block + r->out, &out)) {
			out &= 0xff;
			at += snprintf(line + at, sizeof(line) - (size_t)at, " at %u mV", r->number < 9 ? 300 + out * 25 / 4 : 600 + out * 25 / 2);
		}
	}
	hakios_say("rails: %s:%s\n", c->name, line);
}

static void
rails_thread(void *arg __unused, wait_result_t result __unused)
{
	for (unsigned turn = 0;; turn ^= 1) {
		for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
			choose(&chips[c], turn);
		}
		for (uint32_t waited = 0; waited < every; waited++) {
			sleep_ms(1000);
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
