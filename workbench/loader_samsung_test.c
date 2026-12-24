/*
 * The loader's restart on Samsung's phones and the watchdog of an Exynos (arch/arm64/boot/src/samsung.c), compiled as
 * they are into a host program, with memory where the registers are. A wrong word in INFORM3 leaves the phone where no
 * computer reaches it; a watchdog wound up too short restarts it under a kernel that is well.
 *
 *   loader_samsung_test SCENARIO
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "efi.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static efi_system_table *ST;
static efi_boot_services *BS;

static void
print(const char *format, ...)
{
}

static void registers_live(void);
#define EXYNOS_BARRIER() registers_live()
#include "src/platform.h"
static uint32_t alive_pins[0x80 / 4];
#define EXYNOS990_ALIVE_PINS    ((uint64_t)(uintptr_t)alive_pins)
#include "src/samsung.c"
#define OWN_START_TEST
#include "src/own_start.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- an Exynos: its PMU, its watchdog and that one's clock gate ------------------------------------------------- */

static uint32_t pmu[0x11000 / 4], wdt[4], cmu[0x4000 / 4];
static struct platform phone = { .name = "phone" };
static unsigned rate;                           /* what the watchdog's clock makes of a second */
static bool clock_stuck, restarted, reset_by_uefi;
static uint32_t inform2, inform3, status;       /* ... as they were when the restart was asked for */
static jmp_buf gone;

/* after every write: what the machine makes of it */
static void
registers_live(void)
{
	if (clock_stuck) {
		cmu[WDT_CMU_GATE / 4] &= ~WDT_GATE_ON;
	} else if ((cmu[WDT_CMU_GATE / 4] & (WDT_GATE_MANUAL | WDT_GATE_AUTO)) == 0) {
		cmu[WDT_CMU_GATE / 4] |= WDT_GATE_ON;
	}
	if (pmu[PMU_SWRESET / 4] != 0 && !restarted) {
		restarted = true;
		inform2 = pmu[PMU_INFORM2 / 4];
		inform3 = pmu[PMU_INFORM3 / 4];
		status = pmu[PMU_RST_STAT / 4];
	}
}

static efi_status EFIAPI
stall(uint64_t us)
{
	if (restarted) {
		longjmp(gone, 1);
	}
	if (wdt[WDT_CON / 4] & WDT_CON_ON) {
		wdt[WDT_CNT / 4] -= (uint32_t)(us * rate / 1000000);
	}
	return 0;
}

static void EFIAPI
reset_system(int type, efi_status s, uint64_t size, void *data)
{
	reset_by_uefi = true;
	longjmp(gone, 1);
}

static efi_boot_services services = { .stall = stall };
static efi_runtime_services runtime = { .reset_system = reset_system };
static efi_system_table table = { .rt = &runtime };

static void
machine(void)
{
	memset(pmu, 0, sizeof(pmu));
	memset(cmu, 0, sizeof(cmu));
	pmu[PMU_INFORM2 / 4] = 0x12aa5678;
	pmu[PMU_INFORM3 / 4] = 0xffffffff;
	pmu[PMU_RST_STAT / 4] = 0x1234;
	cmu[WDT_CMU_GATE / 4] = WDT_GATE_AUTO;
	cmu[WDT_CMU_CHANNEL / 4] = WDT_CHANNEL_ON;
	wdt[0] = 0x18021;                       /* as S-Boot leaves it after a cold start */
	wdt[1] = 0x8000;
	wdt[2] = 0x7123;
	phone.exynos_pmu = (uint64_t)(uintptr_t)pmu;
	phone.exynos_watchdog = (uint64_t)(uintptr_t)wdt;
	phone.exynos_watchdog_cmu = (uint64_t)(uintptr_t)cmu;
	rate = 793;                             /* 26 MHz by 256 by 128 */
	clock_stuck = restarted = reset_by_uefi = false;
	exynos_wdt_counts = 0;
	exynos_wdt_rate = 0;
	PLAT = &phone;
	BS = &services;
	ST = &table;
}

/* ---- scenarios -------------------------------------------------------------------------------------------- */

/* a restart goes into recovery, or into download mode or the boot partition when the host asked for that; the reason's other bits are kept */
static void
where_a_restart_goes(void)
{
	static const uint32_t reason[] = { 0x12345604, 0x12345601, 0x12345670 };        /* recovery, download, the boot partition */

	for (volatile int into = 0; into < 3; into++) {
		machine();
		if (setjmp(gone) == 0) {
			restart(into);
		}
		CHECK(restarted && !reset_by_uefi, "the PMU's restart, not UEFI's");
		CHECK(inform2 == 0x124e5678 && inform3 == reason[into] && status == 0,
		    "%d: %#x, %#x, %#x", into, inform2, inform3, status);
	}
	/* another machine: UEFI's; and so before the loader knows which one it is on */
	machine();
	phone.exynos_pmu = 0;
	if (setjmp(gone) == 0) {
		restart(0);
	}
	CHECK(reset_by_uefi && !restarted, "UEFI's");
	machine();
	PLAT = NULL;
	if (setjmp(gone) == 0) {
		restart(1);
	}
	CHECK(reset_by_uefi && !restarted, "UEFI's, with no machine known");
}

/* off: the power chip let go of, and nothing said of a restart, which S-Boot would take for one */
static void
switched_off(void)
{
	machine();
	pmu[PMU_PS_HOLD / 4] = 0x5300;
	power_off();
	CHECK(pmu[PMU_PS_HOLD / 4] == 0x5200, "%#x", pmu[PMU_PS_HOLD / 4]);
	CHECK(pmu[PMU_INFORM2 / 4] == 0x12005678 && pmu[PMU_INFORM3 / 4] == 0 && !restarted, "%#x, %#x", pmu[PMU_INFORM2 / 4],
	    pmu[PMU_INFORM3 / 4]);
	phone.exynos_pmu = 0;                   /* another machine: nothing is touched */
	pmu[PMU_PS_HOLD / 4] = 0x5300;
	power_off();
	CHECK(pmu[PMU_PS_HOLD / 4] == 0x5300, "left alone");
}

/* what follows the phone's own system: a kernel that does not work is not started over and over */
static void
after_its_own_system(void)
{
	CHECK(own_start_next(1, 3, 5, 0) == OWN_OFF && own_start_next(1, 3, 5000, 0) == OWN_OFF, "shut down");
	CHECK(own_start_next(1, 4, 5, 0) == OWN_AGAIN, "asked to start again");
	CHECK(own_start_next(1, 3, 500, 1) == OWN_OFF && own_start_next(1, 4, 500, 1) == OWN_AGAIN, "... whoever is there");
	CHECK(own_start_next(1, 0, 59, 0) == OWN_RECOVERY && own_start_next(1, 1, 0, 0) == OWN_RECOVERY, "ended at once");
	CHECK(own_start_next(1, 0, 60, 0) == OWN_AGAIN, "ended after it had worked");
	CHECK(own_start_next(0, 3, 500, 0) == OWN_RECOVERY, "never started, whatever an earlier one had left as its reason");
	CHECK(own_start_next(1, 0, 500, 1) == OWN_STAY && own_start_next(0, 0, 0, 1) == OWN_STAY, "somebody is there");
}

/* the cores the run before switched off: the PMU lets go of all eight, and keeps what else it watches for */
static void
cores_taken_back(void)
{
	static const uint32_t int_en[] = { 0x1044, 0x10c4, 0x1144, 0x11c4, 0x1344, 0x13c4, 0x1544, 0x15c4 };

	machine();
	pmu[0x10200 / 4] = 0xffffffff;
	pmu[0x10208 / 4] = 0x1ff;
	for (int n = 0; n < 8; n++) {
		pmu[int_en[n] / 4] = 0x8cc;
	}
	exynos_cores_back();
	CHECK(pmu[0x10200 / 4] == 0xffffff00 && pmu[0x1020c / 4] == 0xff, "%#x, %#x", pmu[0x10200 / 4], pmu[0x1020c / 4]);
	for (int n = 0; n < 8; n++) {
		CHECK(pmu[int_en[n] / 4] == 0x8c4, "core %d: %#x", n, pmu[int_en[n] / 4]);
	}
	machine();
	phone.exynos_pmu = 0;                   /* another machine: nothing is touched */
	exynos_cores_back();
}

/* the watchdog S-Boot left on: its clock measured, wound up to the time asked for, its reset let through */
static void
the_watchdog(void)
{
	machine();
	CHECK(exynos_wdt_arm(30000) == 1, "on");
	CHECK(exynos_wdt_rate == 790, "measured over 100 ms: %u", (unsigned)exynos_wdt_rate);
	CHECK(exynos_wdt_counts == 23700 && wdt[WDT_CNT / 4] == 23700 && wdt[WDT_DAT / 4] == 23700, "30 s: %u, %u, %u", exynos_wdt_counts,
	    wdt[WDT_CNT / 4], wdt[WDT_DAT / 4]);
	CHECK(wdt[WDT_CON / 4] == (0xff00u | 0x18 | 0x20 | 1 | 0x10000), "%#x", wdt[WDT_CON / 4]);
	CHECK(pmu[PMU_CL0_INT_EN / 4] == 4, "and its reset is one: %#x", pmu[PMU_CL0_INT_EN / 4]);
	wdt[WDT_CNT / 4] = 5;
	exynos_wdt_pet();
	CHECK(wdt[WDT_CNT / 4] == 23700, "fed: %u", wdt[WDT_CNT / 4]);
	exynos_wdt_set_ms(65000);
	CHECK(wdt[WDT_CNT / 4] == 51350, "65 s: %u", wdt[WDT_CNT / 4]);
	exynos_wdt_set_ms(500000);
	CHECK(wdt[WDT_CNT / 4] == 0xffff, "no more than it counts: %u", wdt[WDT_CNT / 4]);
}

/* no clock, or one that does not count: it is not touched further, and nothing feeds it */
static void
one_that_does_not_run(void)
{
	machine();
	clock_stuck = true;
	CHECK(exynos_wdt_arm(30000) == 0 && wdt[WDT_CON / 4] == 0x18021, "left alone: %#x", wdt[WDT_CON / 4]);
	exynos_wdt_pet();
	exynos_wdt_set_ms(1000);
	CHECK(wdt[WDT_CNT / 4] == 0x7123 && wdt[WDT_DAT / 4] == 0x8000, "and not fed: %#x", wdt[WDT_CNT / 4]);
	machine();
	rate = 0;
	CHECK(exynos_wdt_arm(30000) == 0 && wdt[WDT_CON / 4] == 0, "one that does not count is off: %#x", wdt[WDT_CON / 4]);
	CHECK(pmu[PMU_CL0_INT_EN / 4] == 0, "and its reset stays masked");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "where_a_restart_goes", where_a_restart_goes }, { "switched_off", switched_off },
		{ "after_its_own_system", after_its_own_system }, { "cores_taken_back", cores_taken_back }, { "the_watchdog", the_watchdog },
		{ "one_that_does_not_run", one_that_does_not_run },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
