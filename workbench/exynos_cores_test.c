/*
 * What the Exynos 990's PMU is told around a core that is switched off (drivers/board/exynos_cores.c), over made-up
 * registers: every core has its own bits, one core's going and coming leaves the others' alone, and at the start what
 * the run before left is taken back. And the parts nobody drives: which lose their power, how, and that one is given it back.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#define __builtin_arm_dsb(kind)                 ((void)(kind))
#undef __builtin_arm_yield
#define __builtin_arm_yield()                   abort()         /* (one thread: nobody else can hold it) */
static bool interrupts_on = true;
boolean_t ml_set_interrupts_enabled(boolean_t on) { boolean_t was = interrupts_on; interrupts_on = on; return was; }
#include "board/exynos_cores.c"

void (*psci_smp_core_power)(uint32_t phys_id, bool off);

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static struct hakios_board phone = { .name = "c2s", .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static uint32_t alive[0x4000 / 4], gen[0x1000 / 4], clock_words[PARTS][0x4000 / 4];
static unsigned goes, comes, stubborn;
uint64_t
hakios_test_smc(uint64_t function, uint64_t what, uint64_t access, uint64_t kind)
{
	CHECK(function == SMC_PART && kind == SMC_PART_ACCESS && (access & 0xffff) == 0x0204);
	*(what == SMC_PART_GOES ? &goes : &comes) += 1;
	return 0;
}
/* the registers of the clocks that are to stand still: any place in the parts' pages */
static struct { vm_offset_t at; uint32_t value; } others[256];
static bool dark(vm_offset_t a)
{
	const uint32_t home = rest_home((uint32_t)a);

	return home != 0 && (alive[home / 4 + 1] & 1) == 0;
}
static uint32_t *
reg(vm_offset_t a)
{
	if (a < PMU_ALIVE || a >= PMU_INTR_GEN + 0x1000) {
		if (dark(a)) {
			failures++;
			fprintf(stderr, "FAIL: %lx touched without power\n", (unsigned long)a);
		}
	}
	for (unsigned i = 0; i < PARTS; i++) {
		if (a >= parts[i].clocks && a < parts[i].clocks + 0x4000) {
			return &clock_words[i][(a - parts[i].clocks) / 4];
		}
	}
	if (a >= PMU_ALIVE && a < PMU_INTR_GEN + 0x1000) {
		return a >= PMU_INTR_GEN ? &gen[(a - PMU_INTR_GEN) / 4] : &alive[(a - PMU_ALIVE) / 4];
	}
	for (unsigned i = 0; i < 256; i++) {
		if (others[i].at == 0) {
			others[i].at = a;
			others[i].value = 0x80000001;
		}
		if (others[i].at == a) {
			return &others[i].value;
		}
	}
	abort();
}
uint32_t hakios_test_rd(vm_offset_t a) { return *reg(a); }
void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (a == PMU_INTR_GEN + GROUP1_CLEAR || a == PMU_INTR_GEN + GROUP2_CLEAR) {
		gen[(a - PMU_INTR_GEN) / 4 - 1] &= ~v;  /* (a pending bit is cleared by its place in the next register) */
		return;
	}
	*reg(a) = v;
	for (unsigned i = 0; i < PARTS; i++) {
		if (a == PMU_ALIVE + parts[i].at && i != stubborn) {
			alive[parts[i].at / 4 + 1] = v & 1;     /* (it does as it is told, at once) */
		}
	}
}

int
main(int argc, char **argv __unused)
{
	static const uint32_t mpidr[CORES] = { 0, 1, 2, 3, 4, 5, 0x100, 0x101 };
	static const uint32_t int_en[CORES] = { 0x1044, 0x10c4, 0x1144, 0x11c4, 0x1344, 0x13c4, 0x1544, 0x15c4 };

	if (argc < 2) {
		printf("each_core_its_own\nparts_lose_their_power\nclocks_rest\nclocks_left_alone\n");
		return 0;
	}
	for (unsigned i = 0; i < PARTS; i++) {
		alive[parts[i].at / 4] = alive[parts[i].at / 4 + 1] = 1;
		clock_words[i][PART_CONTROLLER / 4] = PART_ANSWERS;
	}
	for (unsigned i = 0; i < PARTS; i++) {
		clock_words[i][0x600 / 4] = 0x10;
	}
	stubborn = ~0u;
	if (strcmp(argv[1], "parts_lose_their_power") == 0) {
		alive[parts[0].at / 4] = alive[parts[0].at / 4 + 1] = 0;        /* (one is off as it is found) */
		stubborn = 3;                                                   /* ... and one does not let go */
		hakios_exynos_cores_init();
		CHECK(goes == PARTS - 1);
		for (unsigned i = 0; i < PARTS; i++) {
			CHECK((alive[parts[i].at / 4] & 1) == (i == stubborn));
			CHECK(i == 0 || clock_words[i][PART_CONTROLLER / 4] == 0);
		}
		CHECK(comes == 0 && hakios_exynos_part_on(parts[5].at, parts[5].access));
		CHECK(comes == 1 && alive[parts[5].at / 4] == 1);
		for (unsigned i = 0; i < PARTS; i++) {                          /* the camera's part gets its clocks' settings back */
			if (parts[i].at == KEEPS) {
				CHECK(clock_words[i][0x600 / 4] == 0x10 && hakios_exynos_part_on(parts[i].at, parts[i].access));
				clock_words[i][0x600 / 4] = 0x30;
				CHECK(hakios_exynos_part_off(parts[i].at) && (alive[parts[i].at / 4] & 1) == 0);
				clock_words[i][0x600 / 4] = 0;                  /* (what it is without power) */
				CHECK(hakios_exynos_part_on(parts[i].at, parts[i].access) && clock_words[i][0x600 / 4] == 0x30);
			}
		}
		CHECK(!hakios_exynos_part_off(0x1234));
		fprintf(stderr, "exynos_cores_test: %s\n", failures ? "FAILED" : "ok");
		return failures != 0;
	}
	for (unsigned i = 0; i < sizeof(rest_homes) / sizeof(rest_homes[0]); i++) {
		alive[rest_homes[i].at / 4 + 1] = 1;
	}
	if (strncmp(argv[1], "clocks_", 7) == 0) {
		const bool all = strcmp(argv[1], "clocks_rest") == 0;

		boot_args = all ? "domains=0" : "domains=0 rests=0";
		alive[0x1900 / 4 + 1] = 0;                                      /* (the sound's part is off) */
		hakios_exynos_cores_init();
		CHECK(!all || (*reg(0x1a030844) == 0x80000001 && *reg(0x1d020844) == 0x80000001 && *reg(0x1d030844) == 0x80000021));
		CHECK(*reg(0x15820104) == (all ? ~0u : 0x80000001) && *reg(0x15820108) == (all ? 0x80000000 : 0x80000001));
		CHECK(*reg(0x1bc20104) == (all ? 0x7fffffff : 0x80000001) && *reg(0x1bd3623c) == (all ? 1 : 0x80000001));
		CHECK((rests_changed > 100) == all);
		alive[0x1900 / 4 + 1] = 1;                                      /* it has power again: now its own, and nobody else's */
		*reg(0x15820104) = 5;
		hakios_exynos_rests(0x1900);
		CHECK(*reg(0x18c10104) == (all ? ~0u : 0x80000001) && *reg(0x15820104) == 5);
		CHECK(rest_pages[95].map == 0);
		fprintf(stderr, "exynos_cores_test: %s\n", failures ? "FAILED" : "ok");
		return failures != 0;
	}
	gen[GROUP2_ENABLE / 4] = 0xffff00ff;
	for (unsigned n = 0; n < CORES; n++) {
		alive[int_en[n] / 4] = 0x18;
	}
	hakios_exynos_cores_init();
	CHECK(psci_smp_core_power == core_power);
	CHECK(gen[GROUP2_ENABLE / 4] == 0xffff0000);
	for (unsigned n = 0; n < CORES; n++) {
		CHECK(alive[int_en[n] / 4] == 0x10);
	}
	for (unsigned n = 0; n < CORES; n++) {
		gen[GROUP1_PENDING / 4] = 0xffffffff;
		core_power(mpidr[n], true);
		CHECK(gen[GROUP2_ENABLE / 4] == (0xffff0000 | 1u << n));
		CHECK(gen[GROUP1_PENDING / 4] == ~(1u << n | 1u << (n + 8)));
		CHECK(alive[(0x860 + 4 * n) / 4] == 1);
		for (unsigned o = 0; o < CORES; o++) {
			CHECK(alive[int_en[o] / 4] == (o == n ? 0x18 : 0x10));
		}
		gen[GROUP2_PENDING / 4] = 0xffffffff;
		core_power(mpidr[n], false);
		CHECK(gen[GROUP2_ENABLE / 4] == 0xffff0000);
		CHECK(gen[GROUP2_PENDING / 4] == ~(1u << n));
		CHECK(busy == 0 && interrupts_on);
		CHECK(alive[int_en[n] / 4] == 0x10);
	}
	phone.soc = "sm7325";
	psci_smp_core_power = NULL;
	hakios_exynos_cores_init();
	CHECK(psci_smp_core_power == NULL);
	fprintf(stderr, "exynos_cores_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
