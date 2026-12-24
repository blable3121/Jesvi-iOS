/*
 * The flashlight of the Exynos 990 Galaxys (drivers/board/s2mpb02.c), run as it is against a model of its pin bank with the
 * chip on it: never more current than Android's, only the lamp's own bits written, out when the battery is hot, and out at
 * the end of the run whatever was going on.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/s2mpb02.c"

uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#include "i2c_model.h"

static struct bank gpp3 = { 0x10430060, 0x22223333, 0x03 };
static uint8_t regs[64] = { [LAMP_SWITCH] = 0x0b, [0x13] = 0x04, [LAMP_CURRENT] = 0xee, [LAMP_TIME] = 0x7f };
static const uint8_t untouched[64] = { [LAMP_SWITCH] = 0x37, [LAMP_CURRENT] = 0xf0, [LAMP_TIME] = 0xf0 };      /* bits nobody may change */
static unsigned reg_at, given, writes;
static bool stuck;
static int degrees = 30;

static bool has(unsigned address) { return address == CHIP_ADDRESS; }

static void
chip_wrote(const uint8_t *b, unsigned count)
{
	reg_at = b[0];
	given = 0;
	for (unsigned i = 1; i < count; i++, writes++) {
		const uint8_t reg = (uint8_t)(b[0] + i - 1);

		CHECK(reg == LAMP_SWITCH || reg == LAMP_CURRENT || reg == LAMP_TIME, "register %02x written", reg);
		CHECK(((regs[reg] ^ b[i]) & untouched[reg]) == 0, "%02x: %02x became %02x", reg, regs[reg], b[i]);
		CHECK(reg != LAMP_CURRENT || (b[i] & 0x0f) <= 10, "%u mA", (b[i] & 0x0f) * 20);
		if (!stuck) {
			regs[reg] = b[i];
		}
	}
}

static uint8_t chip_give(void) { return regs[(reg_at + given++) % sizeof(regs)]; }
static struct chip chip = { .bank = &gpp3, .scl = 2, .sda = 3, .wrote = chip_wrote, .give = chip_give, .has = has, .was_scl = true, .was_sda = true };

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a == gpp3.at) {
		return gpp3.function;
	}
	CHECK(a == gpp3.at + 4, "a register nobody has: %lx", (unsigned long)a);
	return (gpp3.level & 0xf3) | (uint32_t)!low(&chip, 2) << 2 | (uint32_t)chip.was_sda << 3;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	CHECK(a == gpp3.at || a == gpp3.at + 4, "a register nobody has: %lx", (unsigned long)a);
	CHECK(hakios_exynos_bank_busy == 1 || leaving, "the bank written without having taken it");
	if (a == gpp3.at) {
		CHECK((v & 0xffff00ff) == 0x22220033, "another pin of the bank: %08x", v);
		gpp3.function = v;
	} else {
		CHECK((v & 0xf3) == 0x03, "another pin's level: %02x", v);
		gpp3.level = v;
	}
	wires(&chip);
}

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
int hakios_battery_temperature(void) { return degrees; }

static bool lit_now(void) { return (regs[LAMP_SWITCH] & 0xc0) == 0xc0; }

/* one turn of the thread for LEVEL, as if it had been written to the device */
static void
turn(uint32_t level)
{
	wanted = level;
	asked++;
	torch_step();
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("levels\nwarm\nno_chip\nthe_end\n");
		return 0;
	}
	exynos_pins_map();
	if (strcmp(argv[1], "levels") == 0) {
		CHECK(steps_for(0) == 0 && steps_for(1) == 1 && steps_for(100) == 1 && steps_for(101) == 2 && steps_for(1000) == 10, "the steps");
		turn(1);
		CHECK(lit_now() && regs[LAMP_CURRENT] == 0xe1 && shown == 1, "%02x %02x", regs[LAMP_SWITCH], regs[LAMP_CURRENT]);
		CHECK((regs[LAMP_SWITCH] & LAMP_LOW_BATTERY) == 0 && regs[LAMP_TIME] == 0x7f, "%02x %02x", regs[LAMP_SWITCH], regs[LAMP_TIME]);
		turn(1000);
		CHECK(lit_now() && regs[LAMP_CURRENT] == 0xea, "%02x", regs[LAMP_CURRENT]);
		writes = 0;
		turn(1000);
		CHECK(writes == 0, "%u writes for nothing", writes);
		turn(0);
		CHECK(!lit_now() && shown == 0 && hakios_exynos_bank_busy == 0, "%02x", regs[LAMP_SWITCH]);
	} else if (strcmp(argv[1], "warm") == 0) {
		turn(500);
		CHECK(lit_now(), "dark");
		degrees = 48;
		torch_step();
		CHECK(!lit_now() && shown == 0, "lit at 48 degrees");
		degrees = 45;
		torch_step();
		CHECK(!lit_now(), "lit again by itself");
		turn(0);
		turn(500);
		CHECK(lit_now(), "dark at 45 degrees");
	} else if (strcmp(argv[1], "no_chip") == 0) {
		absent = true;
		turn(500);
		CHECK(shown == 0 && lit == 0, "said to be lit");
		absent = false;
		turn(0);
		stuck = true;
		turn(500);
		CHECK(shown == 0, "said to be lit by a chip that takes nothing");
		stuck = false;
		turn(0);
		turn(500);
		CHECK(shown == 500 && lit_now(), "dark");
		stuck = true;                           /* and one that does not go out: it is tried again */
		turn(0);
		CHECK(lit != 0, "said to be out");
		stuck = false;
		torch_step();
		CHECK(!lit_now() && lit == 0, "not tried again");
	} else {
		turn(700);
		hakios_s2mpb02_quiesce();
		CHECK(!lit_now(), "still lit");
		regs[LAMP_SWITCH] |= 0xc0;
		hakios_exynos_bank_busy = at_the_bus = true;    /* its thread stopped in the middle of a transfer */
		hakios_s2mpb02_quiesce();
		CHECK(!lit_now(), "still lit");
	}
	if (failures == 0) {
		printf("%s ok\n", argv[1]);
	}
	return failures != 0;
}
