/*
 * The touch screen of the Exynos 990 Galaxys (S20+, Note20 Ultra): Samsung's own controller, an S6SY79A, "sec_ts" to
 * their kernel (touchscreen=1). Commands and the sixteen-byte events are those of Samsung's published driver
 * (drivers/input/touchscreen/sec_ts/y79a); the wiring is the phone's device tree's:
 *
 *   touch      I2C 0x48 on gpp5-6 (clock) and gpp5-7 (data); attention on gpa1-0, low while events wait, GIC SPI 8
 *   its power  the display's power chip, an S2DOS05: I2C 0x60 on gpp1-0 and gpp1-1; LDO2 1.8 V, then LDO3 3.0 V
 *
 * Both buses are driven by hand (board/i2c_gpio.h): their serial engines are in reset with the clocks off, and the pins
 * need nothing. The power chip's other outputs feed the panel, so its enable register is only ever changed by those two
 * bits, and only from a value that reads the same twice.
 *
 * The attention line is a level interrupt, as in Samsung's kernel: masked when it comes, let in again once the thread has
 * read all there is. So a finger is posted when the controller has it and nothing runs while nobody touches. Until a
 * first interrupt has been seen the line is looked at as well, and a kernel whose interrupt never comes still has touch.
 *
 *   touchscreen=1      powered, started, its touches posted to /dev/hakios-touch
 *   touchscreen=-1     looked at only: what the power chip and, if it has power, the controller say of themselves
 *   touch_flip=N       bit 0 mirrors left to right, bit 1 top to bottom
 *   touch_scan=N       how often it looks for fingers: 0 60 a second, 2 120 (for a panel that runs at 120)
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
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
#define I2C_GPIO_OWN_PINS
#define I2C_GPIO_HALF_US        2
#define I2C_GPIO_STRETCH_US     25000   /* (the controller holds the clock for milliseconds while it scans) */
#include "exynos_pins.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);

#define ATTENTION               EXYNOS_PIN(PINS_ALIVE, 0x20, 0)
#define ATTENTION_INTID         (32 + 8)
#define EINT_KIND               (exynos_pins[PINS_ALIVE] + 0x704)       /* gpa1's: four bits a pin, 0 while it is low */
#define EINT_MASK               (exynos_pins[PINS_ALIVE] + 0x904)       /* a bit a pin */
#define EINT_PENDING            (exynos_pins[PINS_ALIVE] + 0xa04)       /* ... written 1 to clear */

static struct i2c_gpio touch_bus = { .scl = EXYNOS_PIN(PINS_PERIC1, 0x00, 6), .sda = EXYNOS_PIN(PINS_PERIC1, 0x00, 7) };
static struct i2c_gpio power_bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x20, 0), .sda = EXYNOS_PIN(PINS_PERIC0, 0x20, 1) };
static bool touch_bus_taken, power_bus_taken, power_bank_taken;

static uint32_t flip, scan;
static bool started, leaving, busy;     /* (busy: the thread is at the chips; the run's end waits for it) */
static uint32_t rails_ours;             /* the outputs this driver switched on, and switches off again */
static uint32_t attention_found;        /* the attention pin as it was */
static bool attention_ours;
static volatile uint32_t interrupts;
static int wake;

/* ---- the power chip ----------------------------------------------------------------------------------------- */

#define POWER_ADDRESS           0x60
#define POWER_ENABLE            0x03
#define RAIL_IO                 (1u << 1)       /* LDO2 */
#define RAIL_ANALOG             (1u << 2)       /* LDO3 */
#define RAILS                   (RAIL_IO | RAIL_ANALOG)
#define POWER_IO_VOLTS          0x05
#define POWER_ANALOG_VOLTS      0x06
#define VOLTS_MASK              0x7f
#define VOLTS                   0x0c            /* 1.5 V and 12 steps of 25 mV; 2.7 V and 12 steps */

/* a register that reads the same twice */
static bool
power_read(uint8_t reg, uint8_t *value)
{
	uint8_t again;

	return i2c_gpio_read_regs(&power_bus, POWER_ADDRESS, reg, value, 1) &&
	       i2c_gpio_read_regs(&power_bus, POWER_ADDRESS, reg, &again, 1) && again == *value;
}

static bool
power_write(uint8_t reg, uint8_t value)
{
	return i2c_gpio_write_regs(&power_bus, POWER_ADDRESS, reg, &value, 1);
}

static bool
rail(uint8_t which, bool on)
{
	uint8_t enabled;

	return power_read(POWER_ENABLE, &enabled) &&
	       power_write(POWER_ENABLE, (uint8_t)(on ? enabled | which : enabled & ~which)) &&
	       power_read(POWER_ENABLE, &enabled) && !(enabled & which) == !on;
}

/* An output that is off is set to its voltage and switched on; one that is on is left as it is. */
static bool
rail_on(uint8_t which, uint8_t volts_register, uint8_t enabled)
{
	uint8_t volts;

	if (enabled & which) {
		return true;
	}
	if (!power_read(volts_register, &volts) ||
	    !power_write(volts_register, (uint8_t)((volts & ~VOLTS_MASK) | VOLTS))) {
		return false;
	}
	rails_ours |= which;
	return rail(which, true);
}

static bool
take(struct i2c_gpio *bus, bool *taken)
{
	unsigned clocks = 0;

	if (!*taken && bus == &power_bus) {
		power_bank_taken = exynos_bank_take(200000);    /* (the battery's bus is on the same bank; its turn is 10 ms) */
	}
	if (!*taken) {
		*taken = i2c_gpio_take(bus) || i2c_gpio_unwedge(bus, &clocks);
	}
	if (clocks != 0) {
		hakios_say("sec_ts: a bus was held; %s after %u clocks\n", *taken ? "free" : "still held", clocks);
	}
	return *taken;
}

static void
give_back(struct i2c_gpio *bus, bool *taken)
{
	if (*taken) {
		i2c_gpio_give_back(bus);
		*taken = false;
	}
	if (bus == &power_bus && power_bank_taken) {
		power_bank_taken = false;
		exynos_bank_release();
	}
}

static bool
power_on(bool look)
{
	uint8_t id = 0, enabled = 0;
	bool ok = take(&power_bus, &power_bus_taken) && power_read(0, &id) && power_read(POWER_ENABLE, &enabled);

	hakios_say("sec_ts: the power chip %s: id %02x, outputs on %02x\n", ok ? "answers" : "DOES NOT ANSWER", id, enabled);
	if (ok && !look) {
		ok = rail_on(RAIL_IO, POWER_IO_VOLTS, enabled);
		sleep_ms(1);
		ok = ok && rail_on(RAIL_ANALOG, POWER_ANALOG_VOLTS, enabled);
		if (!ok) {
			hakios_say("sec_ts: the touch controller's power does not come on\n");
		}
	} else if (ok) {
		ok = (enabled & RAILS) == RAILS;
	}
	give_back(&power_bus, &power_bus_taken);
	return ok;
}

/* What was switched on here switched off again, the last first. `spin': on the run's way out. */
static void
power_off(bool spin)
{
	if (rails_ours == 0 || !take(&power_bus, &power_bus_taken)) {
		return;
	}
	if (rails_ours & RAIL_ANALOG && rail(RAIL_ANALOG, false)) {
		rails_ours &= ~RAIL_ANALOG;
	}
	hakios_wait_ms(4, spin);
	if (rails_ours & RAIL_IO && rail(RAIL_IO, false)) {
		rails_ours &= ~RAIL_IO;
	}
	if (rails_ours != 0) {
		hakios_say("sec_ts: the touch controller's power stays on (%x)\n", rails_ours);
	}
	give_back(&power_bus, &power_bus_taken);
}

/* ---- the controller ----------------------------------------------------------------------------------------- */

#define TOUCH_ADDRESS           0x48
#define CMD_SENSE               0x10
#define CMD_NO_SENSE            0x11            /* it looks for no finger any more, and rests */
#define CMD_FIRMWARE_OK         0x21            /* bit 7: its firmware is whole */
#define CMD_DEVICE_ID           0x22
#define CMD_PANEL               0x23            /* the largest x and y, most significant byte first, and more */
#define CMD_FUNCTIONS           0x30
#define CMD_BOOT_STATUS         0x55
#define BOOTLOADER              0x10
#define CMD_ONE_EVENT           0x60
#define CMD_ALL_EVENTS          0x61
#define CMD_FORGET_EVENTS       0x62
#define CMD_SCAN                0x94
#define CMD_FIRMWARE_VERSION    0xa3

#define EVENT                   16
#define EVENTS                  32
#define FINGERS                 10
#define KIND_FINGER             0
#define KIND_STATUS             1
#define KIND_NOTHING            3
#define STATUS_ERROR            1
#define STATUS_INFO             2
#define STATUS_VENDOR           7

static struct { bool down; uint32_t x, y; } finger[FINGERS];
static uint32_t largest_x = 4095, largest_y = 4095;
static uint32_t touches, restarts, reads_failed;

static bool
command(uint8_t what, const uint8_t *bytes, unsigned count)
{
	return i2c_gpio_write_regs(&touch_bus, TOUCH_ADDRESS, what, bytes, count);
}

static bool
answer(uint8_t what, uint8_t *bytes, unsigned count)
{
	return i2c_gpio_read_regs(&touch_bus, TOUCH_ADDRESS, what, bytes, count);
}

static bool
waiting(void)
{
	return !exynos_pin_level(ATTENTION);
}

static bool
sense(void)
{
	static const uint8_t functions[2] = { 0x61, 0x00 };     /* fingers, palm, wet: Samsung's default */
	uint8_t rate[2] = { 1, (uint8_t)scan };                 /* in step with the panel; how often */
	bool ok = command(CMD_FUNCTIONS, functions, sizeof(functions));

	ok = command(CMD_SENSE, NULL, 0) && ok;
	return command(CMD_SCAN, rate, sizeof(rate)) && ok;
}

static void
lift_all(void)
{
	for (unsigned i = 0; i < FINGERS; i++) {
		if (finger[i].down) {
			finger[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, finger[i].x, finger[i].y);
		}
	}
}

static uint32_t
on_display(uint32_t v, uint32_t largest, bool mirrored)
{
	uint32_t out = v >= largest ? 65535 : v * 65535 / largest;

	return mirrored ? 65535 - out : out;
}

static void
finger_event(const uint8_t *e)
{
	unsigned n = (e[0] >> 2 & 0xf) - 1u, action = e[0] >> 6, touch = (e[6] >> 6) << 2 | e[7] >> 6;
	uint32_t x = on_display((uint32_t)e[1] << 4 | e[3] >> 4, largest_x, flip & 1);
	uint32_t y = on_display((uint32_t)e[2] << 4 | (e[3] & 0xf), largest_y, flip & 2);

	/* (a finger, a glove, a palm, a wet finger; the others -- hovering, a cover -- are no touch) */
	if (n >= FINGERS || !(1u << touch & (1u << 0 | 1u << 3 | 1u << 5 | 1u << 6))) {
		return;
	}
	if (action == 3) {
		if (finger[n].down) {
			finger[n].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, n, finger[n].x, finger[n].y);
		}
	} else if (action != 0 && (!finger[n].down || finger[n].x != x || finger[n].y != y)) {
		hakios_touch_post(finger[n].down ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, n, x, y);
		touches += !finger[n].down;
		finger[n].down = true;
		finger[n].x = x;
		finger[n].y = y;
	}
}

static void
event(const uint8_t *e)
{
	unsigned kind = e[0] & 3, status = e[0] >> 2 & 0xf;

	if (kind == KIND_FINGER) {
		finger_event(e);
	} else if (kind == KIND_STATUS && (status == STATUS_ERROR || (status == STATUS_INFO && e[1] == 0 && e[2] == 0x20))) {
		/* it has started again by itself (its watchdog), or says something is wrong */
		hakios_say("sec_ts: the controller says %02x %02x %02x %02x: told to sense again\n", e[0], e[1], e[2], e[3]);
		restarts++;
		lift_all();
		sense();
	}
}

/* All that waits: the first event says how many more there are. False if there was nothing, or nothing to be believed. */
static bool
read_events(void)
{
	static uint8_t rest[EVENT * EVENTS];
	uint8_t first[EVENT];
	unsigned more;

	if (!answer(CMD_ONE_EVENT, first, sizeof(first))) {
		reads_failed++;
		return false;
	}
	if (first[0] == 0) {
		return false;
	}
	if ((first[0] & 3) == KIND_NOTHING) {
		command(CMD_FORGET_EVENTS, NULL, 0);
		lift_all();
		return false;
	}
	more = first[7] & 0x1f;
	if (more != 0 && !answer(CMD_ALL_EVENTS, rest, more * EVENT)) {
		reads_failed++;
		more = 0;
	}
	event(first);
	for (unsigned i = 0; i < more; i++) {
		event(rest + i * EVENT);
	}
	return true;
}

/* Two seconds at most for the controller to say it has started. (One that was running says nothing: not a fault.) */
static void
wait_for_start(void)
{
	uint8_t e[EVENT];

	for (unsigned i = 0; i < 100; i++) {
		if (waiting() && answer(CMD_ONE_EVENT, e, sizeof(e)) && (e[0] & 3) == KIND_STATUS && e[1] == 0 &&
		    ((e[0] >> 2 & 0xf) == STATUS_INFO || (e[0] >> 2 & 0xf) == STATUS_VENDOR)) {
			return;
		}
		sleep_ms(20);
	}
	hakios_say("sec_ts: no word of its start in two seconds\n");
}

static bool
identify(void)
{
	uint8_t id[5] = { 0 }, whole = 0, boot = 0, version[4] = { 0 }, panel[11] = { 0 };
	bool ok = answer(CMD_DEVICE_ID, id, sizeof(id)) && answer(CMD_FIRMWARE_OK, &whole, 1) &&
	    answer(CMD_BOOT_STATUS, &boot, 1) && answer(CMD_FIRMWARE_VERSION, version, sizeof(version)) &&
	    answer(CMD_PANEL, panel, sizeof(panel));
	uint32_t x = (uint32_t)panel[0] << 8 | panel[1], y = (uint32_t)panel[2] << 8 | panel[3];

	hakios_say("sec_ts: the controller %s: id %02x%02x%02x%02x%02x, firmware %02x.%02x.%02x.%02x (%02x, %02x), %u x %u\n",
	    ok ? "answers" : "DOES NOT ANSWER", id[0], id[1], id[2], id[3], id[4], version[0], version[1], version[2], version[3],
	    whole, boot, x, y);
	if (x > 1 && y > 1) {
		largest_x = x - 1;
		largest_y = y - 1;
	}
	if (ok && (boot == BOOTLOADER || !(whole & 0x80))) {
		hakios_say("sec_ts: it has no firmware that runs\n");
		ok = false;
	}
	return ok;
}

/* ---- the attention line as an interrupt --------------------------------------------------------------------- */

static void
attention(__unused void *context, __unused uint32_t intid)
{
	wr(EINT_MASK, rd(EINT_MASK) | 1u << PIN_OF(ATTENTION));
	wr(EINT_PENDING, 1u << PIN_OF(ATTENTION));
	interrupts++;
	thread_wakeup((event_t)&wake);
}

/* let in again; what is held from before goes first, or it would come at once */
static void
attention_again(void)
{
	wr(EINT_PENDING, 1u << PIN_OF(ATTENTION));
	wr(EINT_MASK, rd(EINT_MASK) & ~(1u << PIN_OF(ATTENTION)));
}

static bool
attention_attach(void)
{
	wr(EINT_MASK, rd(EINT_MASK) | 1u << PIN_OF(ATTENTION));
	wr(EINT_KIND, rd(EINT_KIND) & ~(0xfu << (PIN_OF(ATTENTION) * 4)));
	exynos_pin_function(ATTENTION, PIN_INTERRUPT);
	return gic_v3_spi_attach(ATTENTION_INTID, false, attention, NULL) == KERN_SUCCESS;
}

/* ---- the thread --------------------------------------------------------------------------------------------- */

#define TRIES                   5
#define LOOK_MS                 8       /* between two looks at the line while no interrupt has been seen */
#define LOOK_TOUCHED_MS         2       /* ... with a finger down */
#define LOOK_ANYWAY_MS          1000    /* ... and once they have */
#define SILENT_FORGET_MS        1000    /* the line low with nothing to read: its events forgotten, */
#define SILENT_RESTART_MS       5000    /* then all of it started again */

/* The chips are the thread's until done(); false once the run's end has them. */
static bool
begin(void)
{
	__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
done(void)
{
	__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
}

static bool
bring_up(void)
{
	for (unsigned i = 0; i < TRIES && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); i++) {
		if (power_on(false)) {
			sleep_ms(100);
			if (take(&touch_bus, &touch_bus_taken)) {
				wait_for_start();
				if (identify() && sense()) {
					return true;
				}
			} else {
				hakios_say("sec_ts: the touch bus is held low\n");
			}
			give_back(&touch_bus, &touch_bus_taken);
		}
		rails_ours = RAILS;             /* (the next try is a real start: with the power off before it) */
		power_off(false);
		sleep_ms(200);
	}
	return false;
}

/*
 * The display off: the controller looks for fingers a hundred times a second whether anybody sees where to put them, and
 * takes a good part of what the whole phone does then. It is told to stop, and to go on when there is a picture again.
 * Boot-arg touch_rest=0: it goes on.
 */
static volatile bool dark;
static bool resting;
static TUNABLE(uint32_t, touch_rest, "touch_rest", 1);

void
hakios_touch_dark(bool is)
{
	dark = is && touch_rest != 0;
	thread_wakeup((event_t)&wake);
}

/* (with the bus) */
static void
rest_as_told(void)
{
	const bool to = dark;

	if (to == resting) {
		return;
	}
	if (to) {
		lift_all();
		if (!command(CMD_NO_SENSE, NULL, 0)) {
			return;
		}
	} else {
		(void)command(CMD_FORGET_EVENTS, NULL, 0);
		if (!sense()) {
			return;
		}
	}
	resting = to;
}

/* Until something is to be read, or it is time to look anyway. */
static void
wait_for_attention(bool attached)
{
	bool touched = false;

	for (unsigned i = 0; i < FINGERS; i++) {
		touched |= finger[i].down;
	}
	if (resting) {
		assert_wait_timeout((event_t)&wake, THREAD_UNINT, LOOK_ANYWAY_MS, NSEC_PER_MSEC);
		if (!dark) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return;
		}
		attention_again();
		thread_block(THREAD_CONTINUE_NULL);
		return;
	}
	if (!attached) {
		sleep_ms(touched ? LOOK_TOUCHED_MS : LOOK_MS);
		return;
	}
	assert_wait_timeout((event_t)&wake, THREAD_UNINT, interrupts != 0 ? LOOK_ANYWAY_MS : touched ? LOOK_TOUCHED_MS : LOOK_MS,
	    NSEC_PER_MSEC);
	attention_again();
	thread_block(THREAD_CONTINUE_NULL);
}

static void
touch_loop(void)
{
	bool attached = attention_attach();
	uint64_t silent_since = 0;
	bool forgot = false;

	hakios_say("sec_ts: touch screen ready, %s\n", attached ? "by its interrupt" : "looked at only: its interrupt is not to be had");
	while (begin()) {
		uint64_t now = now_us();

		rest_as_told();
		if (!waiting() || read_events()) {
			silent_since = 0;
			forgot = false;
			done();
			if (!waiting()) {
				wait_for_attention(attached);
			}
			continue;
		}
		silent_since = silent_since != 0 ? silent_since : now;
		if (now - silent_since >= SILENT_RESTART_MS * 1000ull) {
			hakios_say("sec_ts: silent for %u s with its line low (%u reads failed): started again\n", SILENT_RESTART_MS / 1000,
			    reads_failed);
			lift_all();
			give_back(&touch_bus, &touch_bus_taken);
			rails_ours = RAILS;
			power_off(false);
			if (!bring_up()) {
				done();
				return;
			}
			silent_since = 0;
			forgot = false;
		} else if (now - silent_since >= SILENT_FORGET_MS * 1000ull && !forgot) {
			forgot = true;
			lift_all();
			command(CMD_FORGET_EVENTS, NULL, 0);
		}
		done();
		sleep_ms(LOOK_MS);
	}
}

static void
sec_ts_thread(void *look, __unused wait_result_t result)
{
	if (!exynos_pins_map() || !begin()) {
		thread_terminate(current_thread());
		return;
	}
	if (look != NULL) {
		if (power_on(true) && take(&touch_bus, &touch_bus_taken)) {
			identify();
			give_back(&touch_bus, &touch_bus_taken);
		}
		done();
		thread_terminate(current_thread());
		return;
	}
	attention_found = exynos_pin_field(ATTENTION, BANK_FUNCTION);
	attention_ours = true;
	exynos_pin_function(ATTENTION, PIN_INPUT);
	if (bring_up()) {
		done();
		touch_loop();
	}
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		hakios_say("sec_ts: no touch screen in this run\n");
	}
	done();
	thread_terminate(current_thread());
}

void
hakios_sec_ts_init(void)
{
	int32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &on, sizeof(on)) || on == 0) {
		return;
	}
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("touch_scan", &scan, sizeof(scan));
	started = true;
	if (kernel_thread_start(sec_ts_thread, on == -1 ? &wake : NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios sec_ts");
		thread_deallocate(thread);
	} else {
		started = false;
	}
}

/* The run's end (loader_return.c): interrupts off, one processor. The controller off if it was off, the pins as found. */
void
hakios_sec_ts_quiesce(void)
{
	if (!started || exynos_pins[PINS_BLOCKS - 1] == 0) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);                  /* (a transfer finished; a stopped processor's never is) */
	}
	if (attention_ours) {
		wr(EINT_MASK, rd(EINT_MASK) | 1u << PIN_OF(ATTENTION));
		exynos_pin_function(ATTENTION, attention_found);
	}
	if (touch_bus_taken) {
		i2c_gpio_stop(&touch_bus);
		give_back(&touch_bus, &touch_bus_taken);
	}
	if (power_bus_taken) {
		i2c_gpio_stop(&power_bus);
	}
	power_off(true);
	give_back(&power_bus, &power_bus_taken);
}
