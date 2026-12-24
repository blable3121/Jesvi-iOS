/*
 * The Exynos 990 Galaxys' battery (drivers/board/max77705.c), run as it is against a model of its pin bank with the chip on
 * it that speaks I2C: what it reads is what Darwin is told, the bank's other pins are left alone, nothing is written to
 * the chip but what headphones in the port need, and it waits its turn on the bank.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/max77705.c"

uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "i2c_model.h"

static struct bank gpp1 = { 0x10430020, 0x33222211, 0x03 };
static bool writes_allowed;
static bool has(unsigned address) { return address == GAUGE_ADDRESS || address == CHARGER_ADDRESS || address == PORT_ADDRESS; }

/* ---- the chip ----------------------------------------------------------------------------------------------- */

static uint16_t gauge_regs[256];
static uint8_t charger_regs[256], port_regs[256];
static unsigned reg_at, given, writes;
static bool port_deaf, charger_stuck;

static void
chip_wrote(const uint8_t *b, unsigned count)
{
	CHECK(count == 1 || writes_allowed, "%u bytes written to %02x", count - 1, addressed);
	reg_at = b[0];
	given = 0;
	for (unsigned i = 1; i < count; i++) {
		const uint8_t reg = (uint8_t)(b[0] + i - 1);

		writes++;
		if (addressed == CHARGER_ADDRESS) {
			CHECK(reg == CHARGER_LOCK || reg == CHARGER_LIMITS || reg == CHARGER_MODE || reg == CHARGER_VOLTS || reg == CHARGER_INPUT, "charger %02x written", reg);
			CHECK(reg == CHARGER_LOCK || (charger_regs[CHARGER_LOCK] & LOCK_OPEN) == LOCK_OPEN, "%02x written while locked", reg);
			if (!charger_stuck || reg != CHARGER_MODE) {
				charger_regs[reg] = b[i];
			}
		} else {
			CHECK(addressed == PORT_ADDRESS && reg >= PORT_ASK && reg <= PORT_ASK_END, "%02x of %02x written", reg, addressed);
			port_regs[reg] = b[i];
			if (reg == PORT_ASK_END && !port_deaf) {
				port_regs[PORT_ANSWER] = port_regs[PORT_ASK];
				port_regs[PORT_EVENTS] = EVENT_ANSWERED;
			}
		}
	}
}

static uint8_t
chip_give(void)
{
	unsigned n = given++;

	if (addressed == PORT_ADDRESS) {
		const uint8_t v = port_regs[reg_at + n];

		if (reg_at + n == PORT_EVENTS) {
			port_regs[PORT_EVENTS] = 0;
		}
		return v;
	}
	return addressed == CHARGER_ADDRESS ? charger_regs[reg_at + n] : (uint8_t)(gauge_regs[reg_at + n / 2] >> (n % 2 * 8));
}

static struct chip chip = { .bank = &gpp1, .scl = 6, .sda = 7, .wrote = chip_wrote, .give = chip_give, .has = has, .was_scl = true, .was_sda = true };

/* the processor's ADC: channels, and what it takes to have it answer */
static uint32_t adc_regs[8], clock_regs[4], thermistor = 1430;
static bool adc_dead;

static uint32_t *
adc_reg(vm_offset_t a)
{
	return a >= ADC && a < ADC + sizeof(adc_regs) ? &adc_regs[(a - ADC) / 4] :
	       a >= ADC_CLOCKS && a < ADC_CLOCKS + sizeof(clock_regs) ? &clock_regs[(a - ADC_CLOCKS) / 4] : NULL;
}

static void
adc_wrote(vm_offset_t a, uint32_t v)
{
	if (a >= ADC) {
		CHECK((clock_regs[0] & CLOCK_ON) == CLOCK_ON && (clock_regs[3] & CLOCK_ON) == CLOCK_ON, "the ADC touched without its clocks");
	}
	if (a == ADC + ADC_INT_PENDING) {
		adc_regs[ADC_INT_PENDING / 4] &= ~v;
	} else {
		*adc_reg(a) = v;
		if (a == ADC + ADC_CON1 && (v & 3) == 3 && !adc_dead) {
			CHECK((adc_regs[1] & 0xf) == THERMISTOR, "channel %u", adc_regs[1] & 0xf);
			adc_regs[ADC_DATA / 4] = 1u << 31 | thermistor;
			adc_regs[ADC_INT_PENDING / 4] = 1;
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (adc_reg(a) != NULL) {
		return *adc_reg(a);
	}
	if (a == gpp1.at) {
		return gpp1.function;
	}
	CHECK(a == gpp1.at + 4, "a register nobody has: %lx", (unsigned long)a);
	if (chip.hold != 0 && --chip.hold == 0) {
		wires(&chip);
	}
	return (gpp1.level & 0x3f) | (uint32_t)(!low(&chip, 6) && chip.hold == 0) << 6 | (uint32_t)chip.was_sda << 7;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (adc_reg(a) != NULL) {
		adc_wrote(a, v);
		return;
	}
	CHECK(a == gpp1.at || a == gpp1.at + 4, "a register nobody has: %lx", (unsigned long)a);
	if (a == gpp1.at) {
		CHECK((v & 0xffffff) == 0x222211, "another pin of the bank: %08x", v);
		gpp1.function = v;
	} else {
		CHECK((v & 0x3f) == 0x03, "another pin's level: %02x", v);
		gpp1.level = v;
	}
	wires(&chip);
}

static struct hakios_board phone = { .name = "c2s", .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
static bool screen;
bool hakios_backlight_display_on(void) { return screen; }

/* the charging, looked at once with the battery at DEGREES (hundredths), and what the chip is then told */
static void
charged(int degrees, bool on, unsigned given, unsigned volts, unsigned taken)
{
	struct hakios_battery_state b;

	CHECK(at_bus(read_all, &b), "no answer");
	b.temperature_hundredths = degrees;
	charging(&b);
	CHECK((charger_regs[CHARGER_MODE] & 0xf) == (on ? 5 : 4), "at %d: mode %02x", degrees, charger_regs[CHARGER_MODE]);
	CHECK((charger_regs[CHARGER_LIMITS] & 0x3f) == given / 50, "at %d: %02x is not %u mA", degrees, charger_regs[CHARGER_LIMITS], given);
	CHECK(charger_regs[CHARGER_VOLTS] == volts, "at %d: volts %02x", degrees, charger_regs[CHARGER_VOLTS]);
	CHECK(charger_regs[CHARGER_INPUT] == taken / 25 - 1, "at %d: %02x is not %u mA", degrees, charger_regs[CHARGER_INPUT], taken);
}

void hakios_battery_report(const struct hakios_battery_state *b) { (void)b; }

int
main(int argc, char **argv)
{
	struct hakios_battery_state b;

	if (argc < 2) {
		printf("what_it_reads\nno_chip\nits_turn\nthe_port\ncharging\n");
		return 0;
	}
	exynos_pins_map();
	gauge_regs[GAUGE_LEVEL] = 0x5780;               /* 87.5 % */
	gauge_regs[GAUGE_VOLTAGE] = 0xd000;             /* 4160 mV */
	gauge_regs[GAUGE_CURRENT] = (uint16_t)-1600;    /* -500 mA */
	thermistor = 1741;                              /* 31.25 C */
	gauge_regs[GAUGE_CHARGE] = 3900;
	gauge_regs[GAUGE_FULL] = 4400;
	gauge_regs[GAUGE_CYCLES] = 12345;
	charger_regs[CHARGER_OK] = 0x1f;
	charger_regs[CHARGER_DOES] = 0x38;
	if (strcmp(argv[1], "what_it_reads") == 0) {
		stretch = 3;
		CHECK(at_bus(read_all, &b), "no answer");
		CHECK(b.present && !b.external && b.status == 2, "present %d external %d status %d", b.present, b.external, b.status);
		CHECK(b.percent_hundredths == 8750, "%d", b.percent_hundredths);
		CHECK(b.voltage_uv == 4160000, "%d", b.voltage_uv);
		CHECK(b.current_ua == -500000, "%d", b.current_ua);
		CHECK(b.temperature_hundredths >= 3120 && b.temperature_hundredths <= 3130, "%d", b.temperature_hundredths);
		CHECK(b.charge_uah == 3900000 && b.full_uah == 4400000 && b.design_uah == 4500000 && b.cycles == 123, "%d %d %d %d",
		    b.charge_uah, b.full_uah, b.design_uah, b.cycles);
		CHECK(gpp1.function == 0x33222211, "the pins as they were: %08x", gpp1.function);
		CHECK(hakios_exynos_bank_busy == 0, "the bank given back");

		charger_regs[CHARGER_OK] |= OK_CABLE;
		charger_regs[CHARGER_DOES] = 0x31;
		gauge_regs[GAUGE_CURRENT] = 3200;
		thermistor = 3206;                      /* -1.5 C */
		CHECK(at_bus(read_all, &b) && b.external && b.status == 1 && b.current_ua == 1000000 && b.temperature_hundredths == -150, "charging: %d %d %d",
		    b.status, b.current_ua, b.temperature_hundredths);
		charger_regs[CHARGER_DOES] = 0x34;
		CHECK(at_bus(read_all, &b) && b.status == 4 && b.percent_hundredths == 10000, "full: %d %d", b.status, b.percent_hundredths);
		charger_regs[CHARGER_DOES] = 0x36;
		CHECK(at_bus(read_all, &b) && b.status == 3, "held back: %d", b.status);
		gauge_regs[GAUGE_STATUS] = STATUS_NO_BATTERY;
		CHECK(at_bus(read_all, &b) && !b.present, "no battery");
		thermistor = 1430;                      /* (TWRP said 38.7 C of it) */
		CHECK(at_bus(read_all, &b) && b.temperature_hundredths >= 3865 && b.temperature_hundredths <= 3875, "%d", b.temperature_hundredths);
		thermistor = 4095;                      /* no thermistor there */
		CHECK(at_bus(read_all, &b) && b.temperature_hundredths == -27300, "%d", b.temperature_hundredths);
		adc_dead = true;
		CHECK(at_bus(read_all, &b) && b.temperature_hundredths == -27300, "%d", b.temperature_hundredths);
	} else if (strcmp(argv[1], "no_chip") == 0) {
		absent = true;
		CHECK(!at_bus(read_all, &b), "an answer from nobody");
		CHECK(gpp1.function == 0x33222211 && hakios_exynos_bank_busy == 0, "left as it was: %08x", gpp1.function);
	} else if (strcmp(argv[1], "the_port") == 0) {
		port_regs[PORT_CC] = 0xd2;              /* (its other bits: how much a charger may give, and the like) */
		CHECK(hakios_max77705_port() == HAKIOS_PORT_DEVICE, "%d", hakios_max77705_port());
		port_regs[PORT_CC] = 0x31;
		CHECK(hakios_max77705_port() == HAKIOS_PORT_COMPUTER, "%d", hakios_max77705_port());
		port_regs[PORT_CC] = 0x40;              /* a pin held, nobody said to be there: at the third look */
		port_regs[PORT_CHARGER] = 0x01;
		CHECK(hakios_max77705_port() == HAKIOS_PORT_EMPTY && hakios_max77705_port() == HAKIOS_PORT_EMPTY &&
		    hakios_max77705_port() == HAKIOS_PORT_PERHAPS, "somebody");
		port_regs[PORT_CHARGER] = 0x81;         /* (with our own 5 V in the port) */
		CHECK(hakios_max77705_port() == HAKIOS_PORT_PERHAPS, "still there");
		port_regs[PORT_CC] = 0x00;
		CHECK(hakios_max77705_port() == HAKIOS_PORT_EMPTY, "gone");
		port_regs[PORT_CC] = 0x40;              /* 5 V that are not ours: no device */
		for (unsigned i = 0; i < 9; i++) {
			CHECK(hakios_max77705_port() == HAKIOS_PORT_EMPTY, "5 V from outside, look %u", i);
		}
		CHECK(writes == 0, "looking writes nothing");
		writes_allowed = true;
		charger_regs[CHARGER_MODE] = 0x15;      /* (its watchdog's bit is not ours) */
		charger_regs[CHARGER_LIMITS] = 0xff;
		charger_regs[CHARGER_LOCK] = 0x80;
		CHECK(hakios_max77705_power(true), "on");
		CHECK(charger_regs[CHARGER_MODE] == 0x1e && charger_regs[CHARGER_LIMITS] == 0x7f && charger_regs[CHARGER_LOCK] == 0x8c, "%02x %02x %02x",
		    charger_regs[CHARGER_MODE], charger_regs[CHARGER_LIMITS], charger_regs[CHARGER_LOCK]);
		CHECK(hakios_max77705_power(false) && charger_regs[CHARGER_MODE] == 0x15, "off: %02x", charger_regs[CHARGER_MODE]);
		charger_stuck = true;
		CHECK(!hakios_max77705_power(true), "it did not turn on");
		port_regs[PORT_EVENTS] = EVENT_ANSWERED;        /* (somebody else's, from before) */
		port_regs[PORT_ANSWER] = 0x55;
		CHECK(hakios_max77705_lines(), "the lines");
		CHECK(port_regs[PORT_ASK] == 6 && port_regs[PORT_ASK + 1] == 9 && port_regs[PORT_ASK_END] == 0, "asked %02x %02x",
		    port_regs[PORT_ASK], port_regs[PORT_ASK + 1]);
		port_regs[PORT_ANSWER] = 0x55;
		(void)hakios_max77705_look();
		CHECK(port_regs[PORT_ASK] == 0x0b, "the last of six: %02x", port_regs[PORT_ASK]);
		hakios_max77705_say();
		port_deaf = true;
		CHECK(!hakios_max77705_lines(), "an answer from nobody");
		absent = true;
		CHECK(hakios_max77705_port() == -1 && !hakios_max77705_power(true), "no chip");
	} else if (strcmp(argv[1], "charging") == 0) {
		const uint8_t cold_volts = 0x18;        /* 4400 mV, after 200 cycles */

		writes_allowed = true;
		charger_regs[CHARGER_OK] = 0x5f;
		charger_regs[CHARGER_MODE] = 0x04;      /* as the firmware leaves it: the cable feeds the phone, not the battery */
		charger_regs[CHARGER_DOES] = 0x38;
		charger_regs[CHARGER_LIMITS] = 0x49;
		gauge_regs[GAUGE_CYCLES] = 25000;
		port_regs[PORT_CHARGER] = 0x81;         /* a computer */
		port_regs[PORT_CC] = 0x51;
		charged(2500, true, 2000, cold_volts, 500);
		CHECK((charger_regs[CHARGER_LIMITS] & 0xc0) == 0x40, "the port's own limit: %02x", charger_regs[CHARGER_LIMITS]);
		charger_regs[CHARGER_DOES] = 0x31;
		writes = 0;
		charged(2500, true, 2000, cold_volts, 500);
		CHECK(writes == 0, "%u writes of what was so already", writes);
		port_regs[PORT_CHARGER] = 0x83;         /* a charger */
		charged(2500, true, 2000, cold_volts, 1800);
		port_regs[PORT_CHARGER] = 0x81;
		port_regs[PORT_CC] = 0x61;              /* a computer with a USB-C port that gives 1.5 A */
		charged(2500, true, 2000, cold_volts, 1500);
		screen = true;
		charged(2500, true, 1000, cold_volts, 1500);
		charged(4050, true, 500, cold_volts, 1500);
		screen = false;
		charged(300, true, 400, cold_volts, 1500);
		charged(-100, false, 400, cold_volts, 1500);
		charged(100, false, 400, cold_volts, 1500);     /* (not before 2 degrees) */
		charged(250, true, 400, cold_volts, 1500);
		charged(4200, true, 1500, 4, 1500);
		charged(4100, true, 1500, 4, 1500);             /* (not before 40) */
		charged(5000, false, 1500, 4, 1500);
		charged(4900, false, 1500, 4, 1500);
		charged(4700, true, 1500, 4, 1500);
		charged(2500, true, 2000, cold_volts, 1500);
		charged(-27300, false, 400, cold_volts, 1500);  /* nobody knows how warm it is */
		charged(2500, true, 2000, cold_volts, 1500);
		/* it holds itself back: a minute, off, and on again */
		charger_regs[CHARGER_DOES] = 0x36;
		for (unsigned i = 0; i < 5; i++) {
			charged(2500, true, 2000, cold_volts, 1500);
		}
		charged(2500, false, 2000, cold_volts, 1500);
		charged(2500, true, 2000, cold_volts, 1500);
		/* its watchdog is fed */
		charger_regs[CHARGER_DOES] = 0x31;
		charger_regs[CHARGER_MODE] |= 0x10;
		charger_regs[CHARGER_LOCK] = 0x8c;
		charged(2500, true, 2000, cold_volts, 1500);
		CHECK(charger_regs[CHARGER_LOCK] == 0x8d && charger_regs[CHARGER_MODE] == 0x15, "%02x %02x", charger_regs[CHARGER_LOCK], charger_regs[CHARGER_MODE]);
		/* no cable */
		charger_regs[CHARGER_OK] = 0x1f;
		charged(2500, false, 2000, cold_volts, 1500);
		/* measured on its battery */
		charger_regs[CHARGER_OK] = 0x5f;
		hakios_battery_alone = 1;
		CHECK(at_bus(read_all, &b), "no answer");
		charging(&b);
		CHECK((charger_regs[CHARGER_MODE] & 0xf) == 0, "%02x", charger_regs[CHARGER_MODE]);
		hakios_battery_alone = 0;
		charged(2500, true, 2000, cold_volts, 1500);
		/* headphones have the port: nothing of it is touched */
		charger_regs[CHARGER_MODE] = 0x0a;
		writes = 0;
		charging(&b);
		CHECK(writes == 0 && charger_regs[CHARGER_MODE] == 0x0a, "%u writes", writes);
	} else {
		hakios_exynos_bank_busy = 1;            /* the touch screen's driver is at its power chip */
		CHECK(!at_bus(read_all, &b), "did not wait its turn");
		CHECK(hakios_exynos_bank_busy == 1 && gpp1.function == 0x33222211, "the other's turn is its own");
		hakios_exynos_bank_busy = 0;
		CHECK(at_bus(read_all, &b), "its turn");
		hakios_max77705_quiesce();
		CHECK(!at_bus(read_all, &b), "after the run's end");
	}
	fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
	return failures != 0;
}
