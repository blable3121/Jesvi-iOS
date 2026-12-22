/*
 * The battery of the Exynos 990 Galaxys: Maxim's MAX77705, fuel gauge and charger in one chip, read over I2C. What it
 * says goes to Darwin's power source through hakios_battery_report() (board/battery.c), as Android would show it.
 *
 *   the bus    gpp1-6 (clock) and gpp1-7 (data), the phone's device tree's hsi2c_7, driven by hand (board/i2c_gpio.h)
 *   0x36       the fuel gauge: registers of 16 bits, low byte first; over a shunt of 5 mOhm a step of current is
 *              0.3125 mA and one of charge 1 mAh (Samsung's max77705_fuelgauge.c, fg_resistor 2)
 *   0x69       the charger: what is on the port, and what the charger is doing (max77705_charger.c)
 *
 * The battery's temperature is not the chip's to tell: its register for that is written by whoever runs the phone (Samsung's
 * kernel; found here is what it was in the last system before this one, for as long as this one runs). It is measured by a
 * thermistor at the processor's own ADC, channel 4 ("adc-temp" in battery_data_c2_common.dtsi, exynos_adc.c's version 3).
 *
 * It is only read: how fast the battery is charged, and when no longer, stays as the firmware set it.
 *
 * The bank's other pins 0 and 1 are the display's power chip's, which board/sec_ts.c talks to when it starts and ends:
 * the two take turns (exynos_bank_take()).
 *
 *   fuel=0     the battery is not looked at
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
#define I2C_GPIO_OWN_PINS
#include "exynos_pins.h"

extern void hakios_battery_report(const struct hakios_battery_state *b);

#define GAUGE_ADDRESS           0x36
#define GAUGE_STATUS            0x00
#define STATUS_NO_BATTERY       (1u << 3)
#define GAUGE_CHARGE            0x05            /* mAh */
#define GAUGE_LEVEL             0x06            /* 1/256 of a percent */
#define GAUGE_VOLTAGE           0x09            /* 78.125 uV */
#define GAUGE_CURRENT           0x0a            /* 312.5 uA, signed: more than 0 into the battery */
#define GAUGE_FULL              0x10            /* mAh, as it has learnt */
#define GAUGE_CYCLES            0x17            /* 1/100 of a cycle */
#define DESIGN_MAH              4500

#define CHARGER_ADDRESS         0x69
#define CHARGER_OK              0xb2
#define OK_CABLE                (1u << 6)
#define OK_WIRELESS             (1u << 5)
#define CHARGER_DOES            0xb4            /* its low four bits: up to 2 charging, 3 and 4 full, 5 to 7 held back */

#define ADC                     0x15c40000ull
#define ADC_CON1                0x00            /* 0: begin; 1: not held in reset; 2: reset */
#define ADC_CON2                0x04            /* 0-3: the channel; 4-6: how long it looks */
#define ADC_DATA                0x08            /* twelve bits */
#define ADC_INT_ENABLE          0x10
#define ADC_INT_PENDING         0x14
#define ADC_CLOCKS              0x15c02000ull   /* CMU_CMGP: its oscillator (+0) and its bus clock (+0xc) */
#define CLOCK_ON                (3u << 20)      /* by hand, and on */
#define THERMISTOR              4

#define LOOK_SECONDS            10
#define TURN_US                 200000

static struct i2c_gpio bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x20, 6), .sda = EXYNOS_PIN(PINS_PERIC0, 0x20, 7) };
static bool leaving, at_the_bus;

static bool
gauge(uint8_t reg, uint32_t *value)
{
	uint8_t b[2];

	if (!i2c_gpio_read_regs(&bus, GAUGE_ADDRESS, reg, b, 2)) {
		return false;
	}
	*value = (uint32_t)b[0] | (uint32_t)b[1] << 8;
	return true;
}

/* One conversion of the ADC's: 0 to 4095, or -1. */
static int
adc_read(unsigned channel)
{
	static vm_offset_t adc, clocks;
	int value = -1;

	if (adc == 0) {
		clocks = ml_io_map(ADC_CLOCKS, 0x1000);
		wr(clocks, rd(clocks) | CLOCK_ON);
		wr(clocks + 0xc, rd(clocks + 0xc) | CLOCK_ON);
		adc = ml_io_map(ADC, 0x1000);
	}
	wr(adc + ADC_CON1, 1u << 2);
	wr(adc + ADC_CON1, 1u << 1);
	wr(adc + ADC_CON2, 6u << 4 | channel);
	wr(adc + ADC_INT_PENDING, 1);
	wr(adc + ADC_INT_ENABLE, 1);                    /* (nobody listens: the pending bit is what says "done") */
	wr(adc + ADC_CON1, rd(adc + ADC_CON1) | 1);
	for (unsigned i = 0; i < 100 && value < 0; i++) {
		spin_us(10);
		if (rd(adc + ADC_INT_PENDING) & 1) {
			value = (int)(rd(adc + ADC_DATA) & 0xfff);
		}
	}
	wr(adc + ADC_INT_ENABLE, 0);
	wr(adc + ADC_INT_PENDING, 1);
	wr(adc + ADC_CON2, 0);
	return value;
}

/* The battery's temperature in hundredths of a degree, by the thermistor's table; far below what can be if there is none. */
static int
battery_degrees(void)
{
	static const struct { int16_t adc, celsius; } table[] = {
		{ 314, 90 }, { 368, 85 }, { 425, 80 }, { 491, 75 }, { 571, 70 }, { 663, 65 }, { 771, 60 }, { 895, 55 }, { 1034, 50 },
		{ 1191, 45 }, { 1377, 40 }, { 1579, 35 }, { 1795, 30 }, { 2022, 25 }, { 2259, 20 }, { 2494, 15 }, { 2730, 10 },
		{ 2946, 5 }, { 3154, 0 }, { 3327, -5 }, { 3484, -10 }, { 3614, -15 }, { 3718, -20 },
	};
	int seen[3], v;

	for (unsigned i = 0; i < 3; i++) {
		seen[i] = adc_read(THERMISTOR);
	}
	/* (the middle one of three) */
	v = seen[0] > seen[1] ? (seen[1] > seen[2] ? seen[1] : seen[0] < seen[2] ? seen[0] : seen[2]) :
	    (seen[0] > seen[2] ? seen[0] : seen[1] < seen[2] ? seen[1] : seen[2]);
	for (unsigned i = 1; i < sizeof(table) / sizeof(table[0]); i++) {
		if (v >= table[i - 1].adc && v <= table[i].adc) {
			return table[i - 1].celsius * 100 - (v - table[i - 1].adc) * 500 / (table[i].adc - table[i - 1].adc);
		}
	}
	return -27300;
}

static bool
read_all(struct hakios_battery_state *b)
{
	uint32_t status, level, volts, amps, charge, full, cycles;
	uint8_t ok, does;

	if (!gauge(GAUGE_STATUS, &status) || !gauge(GAUGE_LEVEL, &level) || !gauge(GAUGE_VOLTAGE, &volts) ||
	    !gauge(GAUGE_CURRENT, &amps) || !gauge(GAUGE_CHARGE, &charge) ||
	    !gauge(GAUGE_FULL, &full) || !gauge(GAUGE_CYCLES, &cycles) ||
	    !i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_OK, &ok, 1) ||
	    !i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_DOES, &does, 1)) {
		return false;
	}
	memset(b, 0, sizeof(*b));
	b->size = sizeof(*b);
	b->present = !(status & STATUS_NO_BATTERY);
	b->external = (ok & (OK_CABLE | OK_WIRELESS)) != 0;
	does &= 0xf;
	b->status = !b->external ? 2 : does <= 2 ? 1 : does <= 4 ? 4 : 3;
	b->percent_hundredths = (int32_t)(level * 100 / 256);
	if (b->percent_hundredths > 10000 || b->status == 4) {
		b->percent_hundredths = 10000;
	}
	b->voltage_uv = (int32_t)(volts * 625 / 8);
	b->current_ua = (int16_t)amps * 625 / 2;
	b->temperature_hundredths = battery_degrees();
	b->charge_uah = (int32_t)charge * 1000;
	b->full_uah = (int32_t)full * 1000;
	b->design_uah = DESIGN_MAH * 1000;
	b->cycles = (int32_t)(cycles / 100);
	return true;
}

/* One look at the chip. False if it did not answer, or the bus was not to be had. */
static bool
look(struct hakios_battery_state *b)
{
	unsigned clocks;
	bool done = false;

	if (!exynos_bank_take(TURN_US)) {
		return false;
	}
	__atomic_store_n(&at_the_bus, true, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && (i2c_gpio_take(&bus) || i2c_gpio_unwedge(&bus, &clocks))) {
		done = read_all(b);
		i2c_gpio_give_back(&bus);
	}
	__atomic_store_n(&at_the_bus, false, __ATOMIC_SEQ_CST);
	exynos_bank_release();
	return done;
}

static void
battery_thread(__unused void *argument, __unused wait_result_t result)
{
	static const char *const states[] = { "?", "charging", "giving charge", "not charging", "full" };
	struct hakios_battery_state b;
	int said = 0;
	unsigned looks = 0;
	uint32_t each = 6;                                      /* (boot-arg battery_say=N: every Nth look said, to measure by) */
	bool silent = false;

	(void)PE_parse_boot_argn("battery_say", &each, sizeof(each));
	each = each == 0 ? 6 : each;
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (look(&b)) {
			hakios_battery_report(&b);
			if (b.status != said || looks++ % each == 0) {      /* (and once a minute) */
				hakios_say("battery: %d.%02d %%, %d mV, %d mA, %d.%02d C, %s; %d of %d mAh, %d cycles\n",
				    b.percent_hundredths / 100, b.percent_hundredths % 100, b.voltage_uv / 1000, b.current_ua / 1000,
				    b.temperature_hundredths / 100, b.temperature_hundredths < 0 ? 0 : b.temperature_hundredths % 100,
				    states[b.status], b.charge_uah / 1000, b.full_uah / 1000, b.cycles);
				said = b.status;
			}
			silent = false;
		} else if (!silent) {
			hakios_say("battery: the MAX77705 does not answer\n");
			silent = true;
		}
		delay_for_interval(LOOK_SECONDS, NSEC_PER_SEC);
	}
}

void
hakios_max77705_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t on = 1;
	thread_t thread;

	PE_parse_boot_argn("fuel", &on, sizeof(on));
	if (on == 0 || board == NULL || strcmp(board->soc, "exynos990") != 0 || !exynos_pins_map()) {
		return;
	}
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios battery");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c): no transfer is begun any more, and one that is under way is let finish. */
void
hakios_max77705_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 50 && __atomic_load_n(&at_the_bus, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (__atomic_load_n(&at_the_bus, __ATOMIC_SEQ_CST)) {
		i2c_gpio_stop(&bus);            /* (its processor is stopped) */
		i2c_gpio_give_back(&bus);
		exynos_bank_release();
	}
}
