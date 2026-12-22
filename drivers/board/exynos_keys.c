/*
 * The Exynos 990 phones' power and volume keys (buttons=1), as button records for /dev/hakios-touch (board/input.h).
 *
 * All three are plain inputs of the always-on pin controller, low while pressed (the phone's device tree, gpio_keys):
 * volume up gpa0-3, volume down gpa0-4, power gpa2-4. This driver only reads their level, 60 times a second; the pins
 * are as the firmware left them, which reads the same keys.
 *
 * A change counts once two looks in a row agree, and a key is believed only after it has been seen released: one held
 * while the system starts is not a press. Power and volume down held together for three seconds bring back the loader,
 * some seconds before the power chip's own reset would cut the run short.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"

#define PINCTRL_ALIVE   0x15850000ull
#define GPA0            0x00u                   /* a bank's registers: four bits a pin for what it is, then its level */
#define GPA2            0x40u
#define LEVELS          0x04u
#define LOOK_MS         16
#define ESCAPE_LOOKS    (3000 / LOOK_MS)

static struct key {
	const char *name;
	uint32_t bank, pin, record;
	bool believed, last, down;
} keys[] = {
	{ .name = "power", .bank = GPA2, .pin = 4, .record = HAKIOS_BUTTON_LOCK },
	{ .name = "volume down", .bank = GPA0, .pin = 4, .record = HAKIOS_BUTTON_VOLUME_DOWN },
	{ .name = "volume up", .bank = GPA0, .pin = 3, .record = HAKIOS_BUTTON_VOLUME_UP },
};
#define NKEYS           (sizeof(keys) / sizeof(keys[0]))

static vm_offset_t pins;
static unsigned both_looks;             /* how long power and volume down have been held together */

static void
look(struct key *k)
{
	bool pressed = (rd(pins + k->bank + LEVELS) >> k->pin & 1) == 0, steady = pressed == k->last;

	k->last = pressed;
	if (!steady || pressed == k->down) {
		k->believed = k->believed || (steady && !pressed);
		return;
	}
	if (!k->believed) {
		return;
	}
	k->down = pressed;
	hakios_say("keys: %s %s\n", k->name, pressed ? "pressed" : "released");
	hakios_touch_post(pressed ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->record, 0, 0);
}

/* One look at all three; true once power and volume down have been held long enough. */
static bool
look_at_all(void)
{
	for (unsigned i = 0; i < NKEYS; i++) {
		look(&keys[i]);
	}
	both_looks = keys[0].down && keys[1].down ? both_looks + 1 : 0;
	return both_looks == ESCAPE_LOOKS;
}

static void
keys_thread(__unused void *argument, __unused wait_result_t result)
{
	for (;;) {
		if (look_at_all()) {
			hakios_say("keys: power and volume down held for 3 s: back to the loader\n");
			loader_return();
		}
		delay_for_interval(LOOK_MS, NSEC_PER_MSEC);
	}
}

void
hakios_exynos_keys_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("buttons", &on, sizeof(on)) || on == 0 || board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return;
	}
	pins = ml_io_map(PINCTRL_ALIVE, 0x1000);
	hakios_say("keys: power, volume down and volume up, looked at every %u ms (gpa0 %02x, gpa2 %02x)\n", LOOK_MS,
	    rd(pins + GPA0 + LEVELS), rd(pins + GPA2 + LEVELS));
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios keys");
		thread_deallocate(thread);
	}
}
