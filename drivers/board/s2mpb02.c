/*
 * Samsung's S2MPB02, the second power chip of the Exynos 990 Galaxys: supplies for the cameras, and the current for the
 * lamp beside them. Here: its bus, and the flashlight. (Facts: the open kernel's leds-s2mpb02.c and s2mpb02.h, the phone's
 * device tree.)
 *
 *   the bus    gpp3-2 (clock) and gpp3-3 (data), the device tree's hsi2c_27, driven by hand (board/i2c_gpio.h); 0x59. The
 *              bank's other half is the sensors' hub's (board/bcm4775.c): the two take turns (exynos_bank_take())
 *   0x14       the lamp's current: the low four bits as a torch, 20 mA a step; the high four as a flash (not used)
 *   0x15       how long it may be lit, likewise: 0xf as Android has it for the torch
 *   0x12       bits 7 and 6: 11 the torch on, 00 off (then the two pins gpp4-0 and gpp4-4 would switch it, both low here: they
 *              are in the speakers' amplifiers' bank); bit 3: the mode for a low battery, off as in Android
 *
 *   torch=1    a look: what the registers hold
 *   torch=3    the flashlight is Darwin's: /dev/hakios-torch takes a level of 0 to 1000 (a 32-bit number), as torch.c's
 *
 * Never more than Android's flashlight gives at its brightest, 200 mA (the device tree's torch_table, 10 steps). With the
 * battery at 48 C the light goes out, and stays out until it is asked for anew below 46 C, as torch.c has it.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "s2mpb02.h"
#define I2C_GPIO_OWN_PINS
#include "exynos_pins.h"

#define CHIP_ADDRESS            0x59
#define LAMP_SWITCH             0x12
#define LAMP_TORCH              (3u << 6)
#define LAMP_LOW_BATTERY        (1u << 3)
#define LAMP_CURRENT            0x14
#define LAMP_TIME               0x15
#define TORCH_BITS              0x0f
#define STEP_MA                 20
#define STEPS_MOST              10
#define TOO_WARM                48
#define COOL_AGAIN              46
#define LEVEL_MOST              1000
#define TURN_US                 200000

static struct i2c_gpio bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x60, 2), .sda = EXYNOS_PIN(PINS_PERIC0, 0x60, 3) };
static bool leaving, at_the_bus;
static volatile uint32_t wanted, asked;         /* the level asked for last; how many times one was */
static uint32_t shown;                          /* the level that is lit */
static uint8_t lit;                             /* ... in steps */

/* ---- the bus ---- */

static bool
take(void)
{
	unsigned clocks;

	if (!exynos_pins_map() || !exynos_bank_take(TURN_US)) {
		return false;
	}
	__atomic_store_n(&at_the_bus, true, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && (i2c_gpio_take(&bus) || i2c_gpio_unwedge(&bus, &clocks))) {
		return true;
	}
	__atomic_store_n(&at_the_bus, false, __ATOMIC_SEQ_CST);
	exynos_bank_release();
	return false;
}

static void
give_back(void)
{
	i2c_gpio_give_back(&bus);
	__atomic_store_n(&at_the_bus, false, __ATOMIC_SEQ_CST);
	exynos_bank_release();
}

static bool
change(uint8_t reg, uint8_t mask, uint8_t bits)
{
	uint8_t is, to;

	if (!i2c_gpio_read_regs(&bus, CHIP_ADDRESS, reg, &is, 1)) {
		return false;
	}
	to = (uint8_t)((is & ~mask) | (bits & mask));
	if (to == is) {
		return true;
	}
	return i2c_gpio_write_regs(&bus, CHIP_ADDRESS, reg, &to, 1) && i2c_gpio_read_regs(&bus, CHIP_ADDRESS, reg, &is, 1) && is == to;
}

bool
hakios_s2mpb02_change(uint8_t reg, uint8_t mask, uint8_t bits)
{
	bool done;

	if (!take()) {
		return false;
	}
	done = change(reg, mask, bits);
	give_back();
	return done;
}

bool
hakios_s2mpb02_read(uint8_t reg, uint8_t *value)
{
	bool done;

	if (!take()) {
		return false;
	}
	done = i2c_gpio_read_regs(&bus, CHIP_ADDRESS, reg, value, 1);
	give_back();
	return done;
}

/* ---- the light ---- */

/* The lamp lit with STEPS of current, 0 out. */
static bool
light(uint8_t steps)
{
	bool done;

	if (!take()) {
		return false;
	}
	if (steps == 0) {
		done = change(LAMP_SWITCH, LAMP_TORCH, 0);
	} else {
		done = change(LAMP_CURRENT, TORCH_BITS, steps) &&
		    (lit != 0 || (change(LAMP_TIME, TORCH_BITS, 0x0f) && change(LAMP_SWITCH, LAMP_TORCH | LAMP_LOW_BATTERY, LAMP_TORCH)));
		if (!done) {
			(void)change(LAMP_SWITCH, LAMP_TORCH, 0);
		}
	}
	give_back();
	return done;
}

static uint8_t
steps_for(uint32_t level)
{
	return (uint8_t)((level * STEPS_MOST + LEVEL_MOST - 1) / LEVEL_MOST);
}

/* The light made what is asked for, if the battery allows it. True: to be looked at again in a second. */
static bool
torch_step(void)
{
	static bool warm, refused;
	const uint32_t level = wanted;
	const int degrees = hakios_battery_temperature();
	uint8_t steps;

	warm = degrees >= TOO_WARM || (warm && degrees >= COOL_AGAIN);
	if (level == 0) {
		refused = false;
	} else if (warm && !refused) {
		refused = true;
		hakios_say("torch: the battery is at %d degrees: no light\n", degrees);
	}
	steps = refused ? 0 : steps_for(level);
	if (steps != lit) {
		if (light(steps)) {
			hakios_say("torch: %u mA\n", steps * STEP_MA);
			lit = steps;
		} else {
			hakios_say("torch: the lamp's chip did not take %u mA\n", steps * STEP_MA);
			if (steps != 0) {
				refused = true;         /* (dark: until it is asked for anew) */
				lit = 0;
			}
		}
	}
	shown = lit != 0 ? level : 0;
	return lit != 0;
}

static void
torch_thread(__unused void *argument, __unused wait_result_t result)
{
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		const uint32_t seen = asked;
		const bool soon = torch_step();

		assert_wait_timeout((event_t)&asked, THREAD_UNINT, soon ? 1 : 3600, NSEC_PER_SEC);
		if (asked != seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(level)) {
		return EINVAL;
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(level)) {
		if ((error = uiomove((caddr_t)&level, sizeof(level), uio)) != 0) {
			return error;
		}
		wanted = level > LEVEL_MOST ? LEVEL_MOST : level;
		__atomic_fetch_add(&asked, 1, __ATOMIC_SEQ_CST);
		thread_wakeup((event_t)&asked);
	}
	return 0;
}

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level = shown;

	return uio_offset(uio) != 0 ? 0 : uiomove((caddr_t)&level, (int)MIN(sizeof(level), (size_t)uio_resid(uio)), uio);
}

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_open, .d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
hakios_s2mpb02_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint8_t is[4] = { 0 };
	uint32_t torch = 0;
	thread_t thread;
	bool answers;
	int major;

	if (!PE_parse_boot_argn("torch", &torch, sizeof(torch)) || torch == 0 || board == NULL ||
	    strcmp(board->soc, "exynos990") != 0 || !exynos_pins_map() || !take()) {
		return;
	}
	answers = i2c_gpio_read_regs(&bus, CHIP_ADDRESS, LAMP_SWITCH, is, sizeof(is));
	give_back();
	if (!answers) {
		hakios_say("torch: the S2MPB02 does not answer\n");
		return;
	}
	hakios_say("torch: the S2MPB02's lamp: switch %02x %02x, current %02x, time %02x\n", is[0], is[1], is[2], is[3]);
	if (torch < 3) {
		return;
	}
	if ((major = cdevsw_add(-1, &torch_cdevsw)) < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
		hakios_say("torch: /dev/hakios-torch cannot be made\n");
		return;
	}
	if (kernel_thread_start(torch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios torch");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c), interrupts off and one processor: a transfer under way is given up, the light put out. */
void
hakios_s2mpb02_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 50 && __atomic_load_n(&at_the_bus, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (__atomic_load_n(&at_the_bus, __ATOMIC_SEQ_CST)) {
		i2c_gpio_stop(&bus);            /* (its processor is stopped) */
		i2c_gpio_give_back(&bus);
	}
	if ((lit != 0 || wanted != 0) && i2c_gpio_take(&bus)) {
		(void)change(LAMP_SWITCH, LAMP_TORCH, 0);
		i2c_gpio_give_back(&bus);
	}
}
