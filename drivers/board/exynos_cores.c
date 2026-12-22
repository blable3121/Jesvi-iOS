/*
 * Switching an Exynos 990's cores off for real. The firmware's CPU_OFF leaves a core in WFI, powered; it is the PMU
 * that takes the power away, and only from a core it was told about first (Samsung's cal_cpu_disable() and
 * cal_cpu_enable(), cal-if/exynos9830/flexpmu_cal_cpu_exynos9830.h). A core that went without a word to the PMU stays
 * warm, and the next CPU_ON for it is answered with success and never seen to arrive.
 *
 * The core itself says so, last thing before CPU_OFF; whoever starts it again takes it back first (psci_smp.c, and the
 * loader for the cores of a run before: samsung.c).
 */
#include <mach/mach_types.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"

extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
extern void (*psci_smp_core_power)(uint32_t phys_id, bool off);         /* osfmk/arm64/psci_smp.c */

#define PMU_ALIVE               0x15860000ull
#define CPU_INFORM(n)           (0x860u + 4 * (n))      /* why the core goes; 1: to have its power taken away */
#define CPU_INT_EN(n)           ((n) < 4 ? 0x1044u + 0x80 * (n) : (n) < 6 ? 0x1344u + 0x80 * ((n) - 4) : 0x1544u + 0x80 * ((n) - 6))
#define CPU_INT_POWER_DOWN      (1u << 3)
#define PMU_INTR_GEN            0x15870000ull
#define GROUP1_PENDING          0x108u                  /* a core's bit, and 8 above it its other one: what would wake it */
#define GROUP1_CLEAR            0x10cu
#define GROUP2_ENABLE           0x200u                  /* a core's bit: its going is watched for */
#define GROUP2_PENDING          0x208u
#define GROUP2_CLEAR            0x20cu
#define CORES                   8

static vm_offset_t pmu, intr;
static uint32_t busy;                                   /* the groups' registers are all cores' */

static void
core_power(uint32_t mpidr, bool off)
{
	unsigned n = mpidr & 0x100 ? 6 + (mpidr & 1) : mpidr & 7;       /* (the M5s are MPIDR's second cluster) */
	boolean_t were_on = ml_set_interrupts_enabled(FALSE);

	while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE) != 0) {
		__builtin_arm_yield();
	}
	if (off) {
		wr(pmu + CPU_INFORM(n), 1);
		wr(intr + GROUP2_ENABLE, rd(intr + GROUP2_ENABLE) | 1u << n);
		wr(intr + GROUP1_CLEAR, rd(intr + GROUP1_PENDING) & (1u << n));
		wr(intr + GROUP1_CLEAR, rd(intr + GROUP1_PENDING) & (1u << (n + 8)));
		wr(pmu + CPU_INT_EN(n), rd(pmu + CPU_INT_EN(n)) | CPU_INT_POWER_DOWN);
	} else {
		wr(intr + GROUP2_ENABLE, rd(intr + GROUP2_ENABLE) & ~(1u << n));
		wr(intr + GROUP2_CLEAR, rd(intr + GROUP2_PENDING) & (1u << n));
		wr(pmu + CPU_INT_EN(n), rd(pmu + CPU_INT_EN(n)) & ~CPU_INT_POWER_DOWN);
	}
	__builtin_arm_dsb(0xf);
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
	ml_set_interrupts_enabled(were_on);
}

void
hakios_exynos_cores_init(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return;
	}
	pmu = ml_io_map(PMU_ALIVE, 0x2000);
	intr = ml_io_map(PMU_INTR_GEN, 0x1000);
	hakios_say("cores: the PMU watches for %02x, their interrupts %x %x %x\n", rd(intr + GROUP2_ENABLE), rd(pmu + CPU_INT_EN(0)),
	    rd(pmu + CPU_INT_EN(4)), rd(pmu + CPU_INT_EN(6)));
	for (unsigned n = 0; n < CORES; n++) {
		core_power(n < 6 ? n : 0x100 | (n - 6), false);         /* (what the run before left said) */
	}
	__atomic_store_n(&psci_smp_core_power, core_power, __ATOMIC_RELEASE);
}
