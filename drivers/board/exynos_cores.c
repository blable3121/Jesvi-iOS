/*
 * Switching an Exynos 990's cores off for real. The firmware's CPU_OFF leaves a core in WFI, powered; it is the PMU
 * that takes the power away, and only from a core it was told about first (Samsung's cal_cpu_disable() and
 * cal_cpu_enable(), cal-if/exynos9830/flexpmu_cal_cpu_exynos9830.h). A core that went without a word to the PMU stays
 * warm, and the next CPU_ON for it is answered with success and never seen to arrive.
 *
 * The core itself says so, last thing before CPU_OFF; whoever starts it again takes it back first (psci_smp.c, and the
 * loader for the cores of a run before: samsung.c).
 *
 * And the parts of the chip nobody here drives: the camera's, the neural and signal processors', the video decoder's,
 * the 2D engine's. S-Boot leaves every one of them under power; Samsung's own system takes it away until somebody asks
 * (exynos-pd.c). Left on they warm a phone that shows its home screen and does nothing else. Taken away once, at the
 * start, the ones inside another first: the firmware is told (it keeps who may reach the part), the part's clock
 * controller stops answering for it, the PMU takes the power (cal-if/exynos9830/flexpmu_cal_local_exynos9830.h, the
 * phone's device tree for what is inside what; facts, no code). Whoever drives one some day gives it its power back.
 * Boot-arg domains=0: all left as they are; domains=MASK: only those of parts[], from bit 0 on.
 */
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "exynos_power.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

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

#define PART_CONTROLLER         0x800u                  /* of a part's clock controller */
#define PART_ANSWERS            (1u << 24)
#define PART_REQUEST            0x3000u                 /* its first clock request, and what says no answer to one will come: */
#define REQUEST_IGNORED         4u
#define SMC_PART                0x82000410ull
#define SMC_PART_GOES           0
#define SMC_PART_COMES          1
#define SMC_PART_ACCESS         2

static const struct part {
	const char *name;
	uint32_t at;                                    /* in the PMU: its power, and 4 on what it is */
	uint32_t clocks;                                /* its clock controller */
	uint32_t access;                                /* who may reach it, for the firmware */
	struct { uint8_t at; bool low; } request[3];    /* clock requests to be answered for: words from 0x3000 on; low: only
	                                                 * their low three bits are written */
} parts[] = {
	{ "dsp2", 0x2e00, 0x19a00000, 0x19a10204, {} },         /* (in dsp1, in dsp0, in dnc) */
	{ "dsp1", 0x1f80, 0x19900000, 0x19910204, {} },
	{ "dsp0", 0x1f00, 0x19800000, 0x19810204, {} },
	{ "npu11", 0x2f00, 0x17f00000, 0x17f10204, {} },        /* (in npu10, in npu01, in npu00, in dnc) */
	{ "npu10", 0x2e80, 0x17e00000, 0x17e10204, {} },
	{ "npu01", 0x2980, 0x17d00000, 0x17d10204, {} },
	{ "npu00", 0x2900, 0x17c00000, 0x17c10204, {} },
	{ "dnc", 0x2000, 0x19600000, 0x19610204, {} },
	{ "dns", 0x1e00, 0x17500000, 0x17510204, {} },          /* (in itp) */
	{ "itp", 0x2580, 0x17400000, 0x17410204, {} },
	{ "ipp", 0x2500, 0x17300000, 0x17310204, {} },
	{ "mcsc", 0x2880, 0x18200000, 0x18210204, {} },
	{ "tnr", 0x2c00, 0x17700000, 0x17710204, { { 0x74 / 4, true }, { 0x78 / 4, true } } },
	{ "vra", 0x2c80, 0x18000000, 0x18010204, {} },
	{ "csis", 0x1d80, 0x17000000, 0x17010204, { { 0xc0 / 4, false }, { 0xc4 / 4, false }, { 0xcc / 4, false } } },
	{ "g2d", 0x2280, 0x18a00000, 0x18a10204, { { 0x64 / 4, true } } },
	{ "mfc", 0x2600, 0x18600000, 0x18610204, {} },
};
#define PARTS                   (sizeof(parts) / sizeof(parts[0]))

/* what the camera's clock controller forgets without power and is given back (Samsung's cmucal: its PLL and its selectors) */
#define KEEPS                   0x1d80
static const uint16_t keep[4] = { 0x1804, 0x1800, 0x610, 0x600 };
static uint32_t kept[4];
static bool is_kept;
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

#ifdef HAKIOS_MMIO_TEST
extern uint64_t hakios_test_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3);
#define smc(f, a, b, c)         hakios_test_smc(f, a, b, c)
#else
static uint64_t
smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}
#endif

static bool
part_off(const struct part *p)
{
	const vm_offset_t clocks = ml_io_map(p->clocks, 0x4000);

	for (unsigned i = 0; p->at == KEEPS && i < 4; i++) {
		kept[i] = rd(clocks + keep[i]);
		is_kept = true;
	}
	for (unsigned i = 0; i < sizeof(p->request) / sizeof(p->request[0]); i++) {
		if (p->request[i].at != 0) {
			const vm_offset_t at = clocks + PART_REQUEST + 4u * p->request[i].at;

			wr(at, (p->request[i].low ? rd(at) & ~7u : 0) | REQUEST_IGNORED);
		}
	}
	(void)smc(SMC_PART, SMC_PART_GOES, p->access, SMC_PART_ACCESS);
	wr(clocks + PART_CONTROLLER, rd(clocks + PART_CONTROLLER) & ~PART_ANSWERS);
	wr(pmu + p->at, rd(pmu + p->at) & ~1u);
	for (unsigned waited = 0; waited < 1000; waited++) {
		if ((rd(pmu + p->at + 4) & 1) == 0) {
			return true;
		}
		spin_us(10);
	}
	wr(pmu + p->at, rd(pmu + p->at) | 1u);          /* (something in it still works: it keeps its power) */
	return false;
}

bool
hakios_exynos_part_on(uint32_t at, uint32_t access)
{
	if (pmu == 0) {
		return false;
	}
	wr(pmu + at, rd(pmu + at) | 1u);
	for (unsigned waited = 0; (rd(pmu + at + 4) & 1) == 0; waited++) {
		if (waited >= 1000) {
			return false;
		}
		spin_us(10);
	}
	(void)smc(SMC_PART, SMC_PART_COMES, access, SMC_PART_ACCESS);
	for (unsigned p = 0; p < PARTS; p++) {
		if (parts[p].at == at && at == KEEPS && is_kept) {
			const vm_offset_t clocks = ml_io_map(parts[p].clocks, 0x4000);

			for (unsigned i = 0; i < 4; i++) {
				wr(clocks + keep[i], kept[i]);
			}
		}
	}
	return true;
}

bool
hakios_exynos_part_off(uint32_t at)
{
	for (unsigned p = 0; pmu != 0 && p < PARTS; p++) {
		if (parts[p].at == at) {
			return part_off(&parts[p]);
		}
	}
	return false;
}

static void
parts_off(void)
{
	uint32_t wanted = ~0u, off = 0, were_off = 0, kept = 0;

	(void)PE_parse_boot_argn("domains", &wanted, sizeof(wanted));
	for (unsigned i = 0; i < PARTS; i++) {
		if ((rd(pmu + parts[i].at + 4) & 1) == 0) {
			were_off |= 1u << i;
		} else if ((wanted >> i & 1) != 0) {
			if (part_off(&parts[i])) {
				off |= 1u << i;
			} else {
				kept |= 1u << i;
				hakios_say("domains: %s does not let go of its power\n", parts[i].name);
			}
		}
	}
	hakios_say("domains: of %u parts nobody drives %05x lost their power now, %05x had none, %05x keep it\n", (unsigned)PARTS, off,
	    were_off, kept);
}

void
hakios_exynos_cores_init(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return;
	}
	pmu = ml_io_map(PMU_ALIVE, 0x4000);
	intr = ml_io_map(PMU_INTR_GEN, 0x1000);
	hakios_say("cores: the PMU watches for %02x, their interrupts %x %x %x\n", rd(intr + GROUP2_ENABLE), rd(pmu + CPU_INT_EN(0)),
	    rd(pmu + CPU_INT_EN(4)), rd(pmu + CPU_INT_EN(6)));
	for (unsigned n = 0; n < CORES; n++) {
		core_power(n < 6 ? n : 0x100 | (n - 6), false);         /* (what the run before left said) */
	}
	__atomic_store_n(&psci_smp_core_power, core_power, __ATOMIC_RELEASE);
	parts_off();
}
