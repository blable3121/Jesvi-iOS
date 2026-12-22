/*
 * What the Exynos 990's PMU is told around a core that is switched off (drivers/board/exynos_cores.c), over made-up
 * registers: every core has its own bits, one core's going and coming leaves the others' alone, and at the start what
 * the run before left is taken back.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#define decl_simple_lock_data(kind, name)       int name
#define LCK_GRP_NULL                            NULL
#define simple_lock_init(l, tag)                (*(l) = 0)
#define simple_lock(l, group)                   (*(l) += 1)
#define simple_unlock(l)                        (*(l) -= 1)
#define __builtin_arm_dsb(kind)                 ((void)(kind))
static bool interrupts_on = true;
static boolean_t ml_set_interrupts_enabled(boolean_t on) { boolean_t was = interrupts_on; interrupts_on = on; return was; }
extern void (*psci_smp_core_power)(uint32_t phys_id, bool off);
#include "board/exynos_cores.c"

void (*psci_smp_core_power)(uint32_t phys_id, bool off);

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static uint32_t alive[0x2000 / 4], gen[0x1000 / 4];
static uint32_t *
reg(vm_offset_t a)
{
	return a >= PMU_INTR_GEN ? &gen[(a - PMU_INTR_GEN) / 4] : &alive[(a - PMU_ALIVE) / 4];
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
}

int
main(int argc, char **argv __unused)
{
	static const uint32_t mpidr[CORES] = { 0, 1, 2, 3, 4, 5, 0x100, 0x101 };
	static const uint32_t int_en[CORES] = { 0x1044, 0x10c4, 0x1144, 0x11c4, 0x1344, 0x13c4, 0x1544, 0x15c4 };

	if (argc < 2) {
		printf("each_core_its_own\n");
		return 0;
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
		CHECK(lock == 0 && interrupts_on);
		CHECK(alive[int_en[n] / 4] == 0x10);
	}
	phone.soc = "sm7325";
	psci_smp_core_power = NULL;
	hakios_exynos_cores_init();
	CHECK(psci_smp_core_power == NULL);
	fprintf(stderr, "exynos_cores_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
