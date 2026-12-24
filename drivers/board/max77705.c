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
 * It is only read: how fast the battery is charged, and when no longer, stays as the firmware set it. For headphones in
 * the port (board/usb_headphones.c) the chip's other two parts are used:
 *
 *   0x25       what is in the USB-C port (its CC pins), and where the port's two data lines go (max77705_cc.c, _usbc.c)
 *   0x69       5 V given to the port by the charger, run backwards (max77705_charger.c, its "OTG")
 *
 * The bank's other pins 0 and 1 are the display's power chip's, which board/sec_ts.c talks to when it starts and ends:
 * the two take turns (exynos_bank_take()).
 *
 *   fuel=0     the battery is not looked at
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
#include "usb_port.h"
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

#define CHARGER_MODE            0xb7            /* its low four bits: 1 charging, 2 to the port, 4 the phone fed, 8 boosting */
#define MODE_TO_PORT            0x0a
#define MODE_CHARGES            0x01
#define MODE_FEEDS              0x04
#define MODE_WATCHED            (1u << 4)       /* its watchdog runs: no more charging if nobody feeds it */
#define CHARGER_LIMITS          0xb9            /* its low six bits: what the battery is given at most, in 50 mA */
#define LIMIT_TO_BATTERY        0x3fu
#define CHARGER_VOLTS           0xbb            /* its low six bits: where charging ends */
#define CHARGER_INPUT           0xc0            /* its low seven bits: what is taken from a cable at most, in 25 mA, less one */
#define LIMIT_TO_PORT           (3u << 6)       /* what the port is given at most: 0 500 mA, 1 900 mA, ... */
#define LIMIT_900_MA            (1u << 6)
#define CHARGER_LOCK            0xbd
#define LOCK_OPEN               (3u << 2)       /* both: the registers above may be written */
#define WATCHDOG_FED            0x01u

#define PORT_ADDRESS            0x25
#define PORT_EVENTS             0x02            /* read, it is 0 again */
#define EVENT_ANSWERED          (1u << 7)
#define PORT_BYTES              12              /* from the events to the last of the status */
#define PORT_CHARGER            0x08            /* its low two bits: a computer 1, one that gives 1.5 A 2, a charger 3 */
#define CHARGER_GIVES           (1u << 7)       /* there are 5 V in the port */
#define PORT_CC                 0x0a            /* its low three bits: enum hakios_port; its high two: the pin that is held */
#define PINS_ENOUGH             3
#define PORT_ASK                0x21            /* a command, up to 32 bytes with it; the last of them written is the word to go */
#define PORT_ASK_END            0x41
#define PORT_ANSWER             0x51
#define ASK_LINES               0x06            /* "CTRL1": where D+ and D- go */
#define ASK_LOOKS               0x0b            /* "CCCTRL1", read; one more: written */
#define LOOK_FOR_ALL            0x1f            /* it looks (0), analog adapters and testers too (1, 2), and takes either part (3, 4) */
#define ASK_SHORTS              0x56            /* which shorts between the port's pins it looks for */
#define SHORTS_ALL              0x07
#define ASK_LIMIT_ITSELF        0x57            /* with 1: how much is taken from a charger is the kernel's to say */
#define ASK_FORGET              0x70            /* no more commands of before */
#define ASK_POWER_ITSELF        0x54            /* with 0: the 5 V for a device are the kernel's to switch, not the chip's own */
#define LINES_TO_PROCESSOR      0x09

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
#define SOON_LOOKS              5               /* a second apart, after a cable came or went */
#define TURN_US                 200000

static struct i2c_gpio bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x20, 6), .sda = EXYNOS_PIN(PINS_PERIC0, 0x20, 7) };
static bool leaving, at_the_bus;
static volatile unsigned soon;                  /* looks still to be made a second apart */
static uint8_t port_says[PORT_BYTES];     /* the port's thread's only */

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
read_all(void *to)
{
	struct hakios_battery_state *b = to;
	uint32_t status, level, volts, amps, charge, full, cycles;
	uint8_t ok, does, mode;

	if (!gauge(GAUGE_STATUS, &status) || !gauge(GAUGE_LEVEL, &level) || !gauge(GAUGE_VOLTAGE, &volts) ||
	    !gauge(GAUGE_CURRENT, &amps) || !gauge(GAUGE_CHARGE, &charge) ||
	    !gauge(GAUGE_FULL, &full) || !gauge(GAUGE_CYCLES, &cycles) ||
	    !i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_OK, &ok, 1) ||
	    !i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_DOES, &does, 1) ||
	    !i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_MODE, &mode, 1)) {
		return false;
	}
	memset(b, 0, sizeof(*b));
	b->size = sizeof(*b);
	b->present = !(status & STATUS_NO_BATTERY);
	/* (the 5 V the phone itself gives headphones are seen as a cable's: nobody charges it then) */
	b->external = (ok & OK_WIRELESS) != 0 || ((ok & OK_CABLE) && (mode & MODE_TO_PORT) != MODE_TO_PORT);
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

/* DO_IT with the bus: false if it was not to be had, or the chip did not answer. */
static bool
at_bus(bool (*do_it)(void *), void *with)
{
	unsigned clocks;
	bool done = false;

	if (!exynos_bank_take(TURN_US)) {
		return false;
	}
	__atomic_store_n(&at_the_bus, true, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && (i2c_gpio_take(&bus) || i2c_gpio_unwedge(&bus, &clocks))) {
		done = do_it(with);
		i2c_gpio_give_back(&bus);
	}
	__atomic_store_n(&at_the_bus, false, __ATOMIC_SEQ_CST);
	exynos_bank_release();
	return done;
}

/* The port has changed: the battery thread looks at once, and each second for a while (the charger takes its time to start). */
static void
stirred(void)
{
	__atomic_store_n(&soon, SOON_LOOKS, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&soon);
}

/* Bits of a charger's register changed. */
static bool
charger_change(uint8_t reg, uint8_t clear, uint8_t set)
{
	uint8_t v;

	if (!i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, reg, &v, 1)) {
		return false;
	}
	v = (uint8_t)((v & ~clear) | set);
	return i2c_gpio_write_regs(&bus, CHARGER_ADDRESS, reg, &v, 1);
}

/*
 * The charging. The firmware leaves it as it happens to stand, most often off: the phone then lives on what a cable gives
 * and takes the rest from its battery. Samsung's own numbers for this battery (the phone's device tree, sec_battery;
 * facts): it is charged between 0 and 50 degrees, slower when it is cold, and to a lower voltage from 42 on; the voltage
 * goes down with its age. While the screen is on it gets 1 A at most (SIOP): the phone warms itself enough then.
 * Boot-arg charge=0: all left as the firmware had it; so it is on any phone but the Note20 Ultra (c2s), whose battery the
 * limits are for. Before charge=1 on another: that battery's own limits, from its device tree.
 */
extern bool hakios_backlight_display_on(void);
volatile uint32_t hakios_battery_alone;         /* not 0 (written from the host): on the battery, cable or not, to measure what it gives */

struct charging { const struct hakios_battery_state *battery; bool screen, changed; uint8_t was[20]; unsigned given, volts, taken; bool on; };

/* The bits MASK of a charger's register, if they are not so already. */
static bool
charger_set(uint8_t reg, uint8_t mask, uint8_t value, bool *changed)
{
	uint8_t v;

	if (!i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, reg, &v, 1)) {
		return false;
	}
	if ((v & mask) == value) {
		return true;
	}
	*changed = true;
	return charger_change(reg, mask, value);
}

static bool
charging_look(void *with)
{
	static bool hot, away;                  /* over 42 degrees; and out of what it may be charged at */
	static unsigned held;                   /* looks in a row at which the chip did not do what it was to */
	struct charging *c = with;
	const struct hakios_battery_state *b = c->battery;
	const int degrees = b->temperature_hundredths;
	uint8_t mode, does, port[3];
	unsigned kind, may;

	if (!i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_OK, c->was, sizeof(c->was)) ||
	    !i2c_gpio_read_regs(&bus, PORT_ADDRESS, PORT_CHARGER, port, sizeof(port))) {
		return false;
	}
	mode = c->was[CHARGER_MODE - CHARGER_OK];
	does = c->was[CHARGER_DOES - CHARGER_OK] & 0xf;
	if ((mode & MODE_TO_PORT) != 0) {
		return true;                    /* (it runs backwards, for headphones) */
	}
	hot = degrees >= 4200 || (hot && degrees > 4000);
	away = degrees >= 5000 || degrees < 0 || (away && (degrees > 4800 || degrees < 200));
	c->on = b->external && b->present && !away;
	c->given = hot ? 1500 : degrees < 500 ? 400 : degrees < 1500 || c->screen ? 1000 : 2000;
	c->given = c->screen && degrees >= 4000 ? 500 : c->given;
	c->volts = hot ? 4200 : b->cycles < 200 ? 4420 : b->cycles < 300 ? 4400 : b->cycles < 700 ? 4380 : b->cycles < 1000 ? 4360 : 4310;
	kind = port[0] & 3;
	may = port[PORT_CC - PORT_CHARGER] >> 4 & 3;            /* what whoever is there says it gives: 0.5, 1.5 or 3 A */
	c->taken = may == 3 || kind == 3 ? 1800 : may == 2 || kind == 2 ? 1500 : 500;

	if (!charger_set(CHARGER_LOCK, LOCK_OPEN, LOCK_OPEN, &c->changed)) {
		return false;
	}
	if ((mode & MODE_WATCHED) && !charger_change(CHARGER_LOCK, 3, WATCHDOG_FED)) {
		return false;
	}
	c->changed = false;
	if (hakios_battery_alone != 0) {
		c->on = false;
		return charger_set(CHARGER_MODE, 0xf, 0, &c->changed);
	}
	/* (done, and the battery down again; or it has held itself back for a minute: off, and on with the next look) */
	held = c->on && (does > 4 || (does == 4 && b->voltage_uv < (int32_t)c->volts * 1000 - 70000)) ? held + 1 : 0;
	if (held >= 6 && (mode & MODE_CHARGES)) {
		held = 0;
		c->on = false;
	}
	return charger_set(CHARGER_VOLTS, 0x3f, (uint8_t)(c->volts <= 4200 ? (c->volts - 4000) / 50 : (c->volts - 4200) / 10 + 4), &c->changed) &&
	       charger_set(CHARGER_LIMITS, LIMIT_TO_BATTERY, (uint8_t)(c->given / 50), &c->changed) &&
	       charger_set(CHARGER_INPUT, 0x7f, (uint8_t)(c->taken / 25 - 1), &c->changed) &&
	       charger_set(CHARGER_MODE, 0xf, c->on ? MODE_FEEDS | MODE_CHARGES : MODE_FEEDS, &c->changed);
}

static void
charging(const struct hakios_battery_state *battery)
{
	struct charging c = { .battery = battery, .screen = hakios_backlight_display_on() };
	const uint8_t *w = c.was;

	if (at_bus(charging_look, &c) && c.changed) {
		hakios_say("battery: %s: up to %u mA to %u mV, up to %u mA from the cable (%02x %02x %02x %02x, %02x %02x %02x %02x %02x %02x %02x %02x, %02x)\n",
		    c.on ? "to be charged" : hakios_battery_alone ? "alone" : "not to be charged", c.given, c.volts, c.taken, w[0], w[1], w[2], w[3], w[5], w[6],
		    w[7], w[8], w[9], w[10], w[11], w[12], w[14]);
		stirred();
	}
}

/* The port's events (four kinds, 0 once read: what is not read holds the chip up) and what it says of itself (eight). */
static bool
port_read(void *value)
{
	return i2c_gpio_read_regs(&bus, PORT_ADDRESS, PORT_EVENTS, value, PORT_BYTES);
}

/* What is in the USB-C port, as its CC pins say: enum hakios_port, or -1: the chip does not answer. */
int
hakios_max77705_port(void)
{
	static unsigned pins;                   /* looks in a row at which a pin was held, and nothing said to be there */
	static uint8_t last;
	uint8_t *v = port_says;
	uint8_t cc;

	if (!at_bus(port_read, v)) {
		return -1;
	}
	cc = v[PORT_CC - PORT_EVENTS];
	if (((v[PORT_CHARGER - PORT_EVENTS] & CHARGER_GIVES) | (cc & 7)) != last) {
		last = (v[PORT_CHARGER - PORT_EVENTS] & CHARGER_GIVES) | (cc & 7);
		stirred();                      /* (a cable came or went: the battery is asked now, not in LOOK_SECONDS) */
	}
	if ((cc & 7) != HAKIOS_PORT_EMPTY || cc >> 6 == 0) {
		pins = 0;
		return cc & 7;
	}
	if (pins < PINS_ENOUGH && (v[PORT_CHARGER - PORT_EVENTS] & CHARGER_GIVES)) {
		pins = 0;                       /* (whoever it is, 5 V come from there) */
	} else if (pins < PINS_ENOUGH) {
		pins++;
	}
	return pins < PINS_ENOUGH ? HAKIOS_PORT_EMPTY : HAKIOS_PORT_PERHAPS;
}

static bool
port_power(void *want)
{
	static uint8_t charges;                 /* as the firmware had it, before the charger ran backwards */
	const bool on = *(bool *)want;
	uint8_t mode;

	if (!i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_MODE, &mode, 1)) {
		return false;
	}
	if (on && (mode & MODE_TO_PORT) == 0) {
		charges = mode & MODE_CHARGES;
	}
	return charger_change(CHARGER_LOCK, 0, LOCK_OPEN) && charger_change(CHARGER_LIMITS, LIMIT_TO_PORT, LIMIT_900_MA) &&
	       charger_change(CHARGER_MODE, on ? MODE_CHARGES : MODE_TO_PORT, on ? MODE_TO_PORT : charges) &&
	       i2c_gpio_read_regs(&bus, CHARGER_ADDRESS, CHARGER_MODE, &mode, 1) &&
	       (mode & MODE_TO_PORT) == (on ? MODE_TO_PORT : 0);
}

/* 5 V to the port, 900 mA at the most, or not. True once the charger says so. */
bool
hakios_max77705_power(bool on)
{
	return at_bus(port_power, &on);
}

struct command { uint8_t ask[2], answer[2]; };

static bool
command_ask(void *with)
{
	const struct command *c = with;
	const uint8_t go = 0;
	uint8_t old;

	/* (an answer nobody took is not this one's) */
	return i2c_gpio_read_regs(&bus, PORT_ADDRESS, PORT_EVENTS, &old, 1) &&
	       i2c_gpio_write_regs(&bus, PORT_ADDRESS, PORT_ASK, c->ask, 2) && i2c_gpio_write_regs(&bus, PORT_ADDRESS, PORT_ASK_END, &go, 1);
}

static bool
command_answered(void *with)
{
	struct command *c = with;
	uint8_t events;

	return i2c_gpio_read_regs(&bus, PORT_ADDRESS, PORT_EVENTS, &events, 1) && (events & EVENT_ANSWERED) &&
	       i2c_gpio_read_regs(&bus, PORT_ADDRESS, PORT_ANSWER, c->answer, 2);
}

/* The port's own processor asked WHAT with one byte: the byte it answers, or -1: no answer. */
static int
command(uint8_t what, uint8_t with)
{
	struct command c = { .ask = { what, with } };

	if (!at_bus(command_ask, &c)) {
		return -1;
	}
	for (unsigned ms = 0; ms < 500; ms += 20) {
		delay_for_interval(20, NSEC_PER_MSEC);
		if (at_bus(command_answered, &c)) {
			return c.answer[0] == what ? c.answer[1] : -1;
		}
	}
	return -1;
}

/* The port's D+ and D- to the processor (they may go to a modem, or nowhere). True if the chip has answered that. */
bool
hakios_max77705_lines(void)
{
	return command(ASK_LINES, LINES_TO_PROCESSOR) >= 0;
}

/*
 * What Samsung's driver tells the chip as it starts. The chip looks for whatever may be plugged in, not only for who gives
 * it power. True if it has taken that.
 */
bool
hakios_max77705_look(void)
{
	const int shorts = command(ASK_SHORTS, SHORTS_ALL), limit = command(ASK_LIMIT_ITSELF, 1), power = command(ASK_POWER_ITSELF, 0),
	    was = command(ASK_LOOKS, 0), now = command(ASK_LOOKS + 1, LOOK_FOR_ALL), is = command(ASK_LOOKS, 0);

	hakios_say("usb-c: the chip looked for %x, asked for %x (%x), looks for %x; its own 5 V off: %x, limits off: %x, shorts seen: %x\n", was,
	    LOOK_FOR_ALL, now, is, power, limit, shorts);
	return is == LOOK_FOR_ALL;
}

/* Something has been pulled out: what the chip still had to do for it is forgotten, as Samsung's driver has it. */
void
hakios_max77705_left(void)
{
	hakios_say("usb-c: the chip forgets who left (%x)\n", command(ASK_FORGET, 0));
}

/* What it had to say of the port at the last look, for the log, when that is something new. */
void
hakios_max77705_say(void)
{
	static uint8_t last[PORT_BYTES];
	const uint8_t *v = port_says;

	if (memcmp(v, last, PORT_BYTES) != 0) {
		memcpy(last, v, PORT_BYTES);
		hakios_say("usb-c: events %02x %02x %02x %02x, status %02x %02x, charger %02x, CC %02x %02x, power %02x %02x\n", v[0], v[1], v[2], v[3],
		    v[4], v[5], v[6], v[8], v[9], v[10], v[11]);
	}
}

static void
battery_thread(__unused void *argument, __unused wait_result_t result)
{
	static const char *const states[] = { "?", "charging", "giving charge", "not charging", "full" };
	struct hakios_battery_state b;
	int said = 0;
	unsigned looks = 0;
	uint32_t charge = strcmp(hakios_board()->name, "c2s") == 0;     /* (the limits are this battery's, not another phone's) */
	uint32_t each = 6;                                      /* (boot-arg battery_say=N: every Nth look said, to measure by) */
	bool silent = false;

	(void)PE_parse_boot_argn("battery_say", &each, sizeof(each));
	each = each == 0 ? 6 : each;
	(void)PE_parse_boot_argn("charge", &charge, sizeof(charge));
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (at_bus(read_all, &b)) {
			hakios_battery_report(&b);
			if (b.status != said || looks++ % each == 0) {      /* (and once a minute) */
				hakios_say("battery: %d.%02d %%, %d mV, %d mA, %d.%02d C, %s; %d of %d mAh, %d cycles\n",
				    b.percent_hundredths / 100, b.percent_hundredths % 100, b.voltage_uv / 1000, b.current_ua / 1000,
				    b.temperature_hundredths / 100, b.temperature_hundredths < 0 ? 0 : b.temperature_hundredths % 100,
				    states[b.status], b.charge_uah / 1000, b.full_uah / 1000, b.cycles);
				said = b.status;
			}
			silent = false;
			if (charge != 0) {
				charging(&b);
			}
		} else if (!silent) {
			hakios_say("battery: the MAX77705 does not answer\n");
			silent = true;
		}
		assert_wait_timeout((event_t)&soon, THREAD_UNINT, soon != 0 ? 1 : LOOK_SECONDS, NSEC_PER_SEC);
		if (soon != 0) {
			soon--;
		}
		thread_block(THREAD_CONTINUE_NULL);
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
