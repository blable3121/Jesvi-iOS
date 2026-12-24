/* Part of the loader (included by loader.c, not compiled alone): a restart, and an Exynos' own way of it and its watchdog. */
/* ------------------------------------------------------------------------ */
/*
 * S-Boot reads two words of the PMU at a start: INFORM2, whose bits 23:16 say that this is a restart and not a cable that
 * was plugged in, and INFORM3, what to start (Samsung's drivers/samsung/sec_reboot.c). Written before anything can go
 * wrong, they hold for every way the phone restarts, the watchdog's included: whatever happens under the loader or the
 * kernel, it comes back in its recovery system, where a computer reaches it.
 */
#define PMU_PS_HOLD             0x030c          /* bit 8: the power chip is told to stay on */
#define PMU_RST_STAT            0x0404
#define PMU_INFORM2             0x0808u
#define PMU_INFORM3             0x080cu
#define PMU_CL0_INT_EN          0x1244          /* CLUSTER0_NONCPU_INT_EN; bit 2: the watchdog's reset is one */
#define PMU_SWRESET             0x3a00
#define INFORM3_DOWNLOAD        0x12345601u
#define INFORM3_RECOVERY        0x12345604u
#define INFORM3_BOOT            0x12345670u     /* a plain restart: what is in the boot partition */

/* the watchdog of cluster 0 (Linux's s3c2410_wdt.c, "exynos9-v3"): 16 bits, counted down */
#define WDT_CON                 0x00
#define  WDT_CON_RESET          (1u << 0)
#define  WDT_CON_ON             (1u << 5)
#define  WDT_CON_SLOWEST        (0xffu << 8 | 3u << 3)  /* by 256, by 128: some 80 s in all from 26 MHz */
#define  WDT_CON_NOT_IN_DEBUG   (1u << 16)
#define WDT_DAT                 0x04
#define WDT_CNT                 0x08
#define WDT_CMU_GATE            0x2048                  /* its clock's gate and its channel in CMU_PERIS */
#define  WDT_GATE_ON            (1u << 21)
#define  WDT_GATE_MANUAL        (1u << 20)
#define  WDT_GATE_AUTO          (1u << 28)
#define WDT_CMU_CHANNEL         0x3030
#define  WDT_CHANNEL_ON         (1u << 0)
#define  WDT_CHANNEL_CLOCK      (1u << 1)

#ifndef EXYNOS_BARRIER                          /* (the tests' registers are memory) */
#define EXYNOS_BARRIER()        __asm__ volatile ("dsb sy" ::: "memory")
#endif

static const struct platform *PLAT;
static uint32_t exynos_wdt_counts;                      /* what the watchdog is wound up to, 0: it is off */
static uint64_t exynos_wdt_rate;                        /* its counts in a second, measured */

static uint32_t
exynos_rd(uint64_t address)
{
	return *(volatile uint32_t *)(uintptr_t)address;
}

static void
exynos_wr(uint64_t address, uint32_t value)
{
	*(volatile uint32_t *)(uintptr_t)address = value;
	EXYNOS_BARRIER();
}

static void
exynos_start_into(uint32_t what)
{
	exynos_wr(PLAT->exynos_pmu + PMU_INFORM2, (exynos_rd(PLAT->exynos_pmu + PMU_INFORM2) & ~(0xffu << 16)) | 0x4eu << 16);
	exynos_wr(PLAT->exynos_pmu + PMU_INFORM3, what);
}

/* A restart now: 1 into the phone's download mode, 2 into its boot partition again, 0 as this machine restarts. */
static void
restart(int into)
{
	if (PLAT != NULL && PLAT->exynos_pmu != 0) {
		exynos_start_into(into == 1 ? INFORM3_DOWNLOAD : into == 2 ? INFORM3_BOOT : INFORM3_RECOVERY);
		exynos_wr(PLAT->exynos_pmu + PMU_RST_STAT, 0);
		exynos_wr(PLAT->exynos_pmu + PMU_SWRESET, 1u << 1);
		BS->stall(1000000);
	}
	ST->rt->reset_system(0 /* EfiResetCold */, 0, 0, NULL);
	for (;;) {
	}
}

/*
 * Off, as Samsung's own power-off does it: the power chip is not told to stay on any more -- once the power key is let go,
 * which would start the phone again. With a charger in, the power chip starts it by itself: then this is a restart. Comes
 * back only on a machine that does not know how, or that stays on.
 */
#define EXYNOS990_PMU           0x15860000u
#ifndef EXYNOS990_ALIVE_PINS
#define EXYNOS990_ALIVE_PINS    0x15850000u     /* gpa0-3 volume up, gpa0-4 volume down, gpa2-4 power: low while pressed */
#endif
#define ALIVE_GPA0_LEVELS       0x04
#define ALIVE_GPA2_LEVELS       0x44

static int
exynos_key_held(uint32_t levels, unsigned pin)
{
	return PLAT != NULL && PLAT->exynos_pmu == EXYNOS990_PMU && (exynos_rd(EXYNOS990_ALIVE_PINS + levels) >> pin & 1) == 0;
}

static void
power_off(void)
{
	if (PLAT == NULL || PLAT->exynos_pmu == 0) {
		return;
	}
	for (int i = 0; i < 100 && exynos_key_held(ALIVE_GPA2_LEVELS, 4); i++) {
		BS->stall(100000);
	}
	exynos_wr(PLAT->exynos_pmu + PMU_INFORM2, exynos_rd(PLAT->exynos_pmu + PMU_INFORM2) & ~(0xffu << 16));
	exynos_wr(PLAT->exynos_pmu + PMU_INFORM3, 0);
	exynos_wr(PLAT->exynos_pmu + PMU_PS_HOLD, exynos_rd(PLAT->exynos_pmu + PMU_PS_HOLD) & ~(1u << 8));
	BS->stall(3000000);
}

/*
 * What the run before told the PMU of the cores it switched off (the kernel's board/exynos_cores.c) is taken back before
 * one of them is started again: the firmware's CPU_ON waits for ever for a core the PMU still holds.
 */
#define PMU_INTR_GEN            0x10000         /* past the PMU */
#define PMU_GRP2_ENABLE         (PMU_INTR_GEN + 0x200)
#define PMU_GRP2_PENDING        (PMU_INTR_GEN + 0x208)
#define PMU_GRP2_CLEAR          (PMU_INTR_GEN + 0x20c)
#define PMU_CPU_POWER_DOWN      (1u << 3)
static void
exynos_cores_back(void)
{
	static const uint16_t int_en[8] = { 0x1044, 0x10c4, 0x1144, 0x11c4, 0x1344, 0x13c4, 0x1544, 0x15c4 };
	uint64_t pmu = PLAT->exynos_pmu;

	if (pmu == 0) {
		return;
	}
	exynos_wr(pmu + PMU_GRP2_ENABLE, exynos_rd(pmu + PMU_GRP2_ENABLE) & ~0xffu);
	exynos_wr(pmu + PMU_GRP2_CLEAR, exynos_rd(pmu + PMU_GRP2_PENDING) & 0xffu);
	for (int n = 0; n < 8; n++) {
		exynos_wr(pmu + int_en[n], exynos_rd(pmu + int_en[n]) & ~PMU_CPU_POWER_DOWN);
	}
}

static void
exynos_wdt_pet(void)
{
	if (exynos_wdt_counts != 0) {
		exynos_wr(PLAT->exynos_watchdog + WDT_CNT, exynos_wdt_counts);
	}
}

static void
exynos_wdt_set_ms(uint64_t ms)
{
	uint64_t counts = ms * exynos_wdt_rate / 1000;

	if (exynos_wdt_counts != 0) {
		exynos_wdt_counts = counts > 0xffff ? 0xffff : counts == 0 ? 1 : (uint32_t)counts;
		exynos_wr(PLAT->exynos_watchdog + WDT_DAT, exynos_wdt_counts);
		exynos_wdt_pet();
	}
}

/*
 * S-Boot leaves this watchdog on after a cold start, with a time of its own: it is stopped, and started again as it is
 * wanted here once it has been seen to count (its clock's rate is measured, not believed). Returns whether it is on.
 */
static int
exynos_wdt_arm(uint64_t ms)
{
	uint64_t wdt = PLAT->exynos_watchdog, cmu = PLAT->exynos_watchdog_cmu;
	uint32_t was_con, was_count, gate, channel, count;

	if (cmu != 0) {
		gate = exynos_rd(cmu + WDT_CMU_GATE);
		channel = exynos_rd(cmu + WDT_CMU_CHANNEL);
		exynos_wr(cmu + WDT_CMU_GATE, gate & WDT_GATE_MANUAL ? gate | WDT_GATE_ON : gate & ~WDT_GATE_AUTO);
		exynos_wr(cmu + WDT_CMU_CHANNEL, (channel & ~WDT_CHANNEL_ON) | WDT_CHANNEL_CLOCK);
		print("watchdog: its clock's gate %x, channel %x; now %x, %x\n", (uint64_t)gate, (uint64_t)channel,
		    (uint64_t)exynos_rd(cmu + WDT_CMU_GATE), (uint64_t)exynos_rd(cmu + WDT_CMU_CHANNEL));
		if ((exynos_rd(cmu + WDT_CMU_GATE) & WDT_GATE_ON) == 0) {
			print("watchdog: its clock does not come on: left alone\n");
			return 0;
		}
	}
	was_con = exynos_rd(wdt + WDT_CON);
	was_count = exynos_rd(wdt + WDT_CNT);
	exynos_wr(wdt + WDT_CON, 0);
	exynos_wr(wdt + WDT_DAT, 0xffff);
	exynos_wr(wdt + WDT_CNT, 0xffff);
	exynos_wr(wdt + WDT_CON, WDT_CON_SLOWEST | WDT_CON_NOT_IN_DEBUG | WDT_CON_ON);
	BS->stall(100000);
	count = exynos_rd(wdt + WDT_CNT);
	exynos_wdt_rate = (0xffff - (uint64_t)count) * 10;
	print("watchdog: S-Boot left it %s (%x, at %x); %d counts a second\n", was_con & WDT_CON_ON ? "on" : "off",
	    (uint64_t)was_con, (uint64_t)was_count, exynos_wdt_rate);
	if (exynos_wdt_rate == 0) {
		exynos_wr(wdt + WDT_CON, 0);
		return 0;
	}
	exynos_wr(PLAT->exynos_pmu + PMU_CL0_INT_EN, exynos_rd(PLAT->exynos_pmu + PMU_CL0_INT_EN) | 1u << 2);
	exynos_wdt_counts = 1;
	exynos_wdt_set_ms(ms);
	exynos_wr(wdt + WDT_CON, WDT_CON_SLOWEST | WDT_CON_NOT_IN_DEBUG | WDT_CON_ON | WDT_CON_RESET);
	print("watchdog: on, %d ms\n", (uint64_t)exynos_wdt_counts * 1000 / exynos_wdt_rate);
	return 1;
}
