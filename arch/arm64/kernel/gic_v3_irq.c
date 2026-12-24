/*
 * Minimal GICv3 support for generic (non-Apple) ARMv8 boards.
 *
 * Open-source XNU has no interrupt controller driver: on Apple hardware that
 * is a kext (AppleInterruptController), and the timer arrives as FIQ. Here
 * everything is a Group 1 IRQ, which is what an EL1 guest gets from a stock
 * hypervisor or from QEMU's virt machine:
 *
 *   - the CPU interface is driven through the ICC_*_EL1 system registers
 *   - the EL1 virtual timer PPI is routed to the kernel's rtclock
 *   - with more than one processor (psci_smp.c), two software-generated
 *     interrupts carry the kernel's signals between them: cpu_signal() and
 *     the order to stop when the system goes back to the boot loader
 *   - a shared peripheral interrupt (SPI, numbers 32 to 1019) is a driver's once it
 *     is attached (gic_v3_spi_attach()): configured, routed to the processor that
 *     attaches it, enabled, and its handler called in interrupt context for each
 *     one that arrives, before it is ended
 *   - any other interrupt that fires is masked (an LPI cannot be, here) and
 *     counted, until a real driver registers a handler for it
 *
 * Every processor has its own CPU interface, redistributor frame and timer,
 * and sets them up for itself (gic_v3_irq_cpu_init(), from PE_init_cpu()).
 *
 * Registers come from the device tree node /arm-io/gic:
 *   reg = <distributor offset, size, redistributor offset, size>
 *
 * A GICv2 (compatible "arm,gic-400": the Exynos 990) is driven by the same code; the differences are gic_v2's:
 *   reg = <distributor offset, size, CPU interface offset, size>
 *   - the CPU interface is memory (GICC), each processor seeing its own at the one address
 *   - there is no redistributor: interrupts 0 to 31 are the distributor's first words, banked the same way
 *   - an interrupt is sent to a CPU interface's number, which is the SoC's wiring and not the MPIDR: each
 *     processor reads its own (gic_v2_self()) when it comes up
 */
#include <mach/mach_types.h>
#include <kern/debug.h>
#include <kern/simple_lock.h>
#include <os/atomic_private.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>

#if defined(GENERIC_GIC_V3_IRQ)

#define GICD_CTLR               0x0000
#define GICD_CTLR_ENABLE_G1NS   (1u << 1)
#define GICD_CTLR_ARE_NS        (1u << 4)
#define GICD_CTLR_RWP           (1u << 31)
#define GICD_IGROUPR(n)         (0x0080 + 4 * (n))
#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_ICPENDR(n)         (0x0280 + 4 * (n))
#define GICD_ICACTIVER(n)       (0x0380 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0c00 + 4 * (n))
#define GICD_IGRPMODR(n)        (0x0d00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
#define GICD_ICENABLERE(n)      (0x1400 + 4 * (n))  /* the extended SPIs', from GIC_INTID_ESPI_MIN on */
#define GICD_SIZE_LEAST         0x10000     /* every register above lies in the first 64 KB */

#define GICR_FRAME_SIZE         0x20000     /* RD_base + SGI_base per CPU */
#define GICR_TYPER              0x0008
#define GICR_TYPER_LAST         (1u << 4)
#define GICR_TYPER_VLPIS        (1u << 1)   /* GICv4: two more 64 KB frames (VLPI_base, reserved) */
#define GICR_WAKER              0x0014
#define GICR_WAKER_PROCSLEEP    (1u << 1)
#define GICR_WAKER_CHILDASLEEP  (1u << 2)
#define GICR_SGI_BASE           0x10000
#define GICR_IGROUPR0           (GICR_SGI_BASE + 0x0080)
#define GICR_ISENABLER0         (GICR_SGI_BASE + 0x0100)
#define GICR_ICENABLER0         (GICR_SGI_BASE + 0x0180)
#define GICR_ICPENDR0           (GICR_SGI_BASE + 0x0280)
#define GICR_ICACTIVER0         (GICR_SGI_BASE + 0x0380)
#define GICR_IPRIORITYR(n)      (GICR_SGI_BASE + 0x0400 + (n))
#define GICR_IGRPMODR0          (GICR_SGI_BASE + 0x0d00)

#define GIC_SGI_SIGNAL          0           /* cpu_signal(): another processor wants this one's attention */
#define GIC_SGI_STOP            1           /* psci_smp_stop_here(): the system is going back to the boot loader */
#define GIC_INTID_VTIMER        27          /* EL1 virtual timer PPI */
#define GIC_INTID_SPI_MIN       32
#define GIC_INTID_SPURIOUS_MIN  1020
#define GIC_INTID_SPURIOUS_MOST 1023        /* 1020 to 1023 are no interrupt; above them there are others */
#define GIC_INTID_ESPI_MIN      4096        /* extended SPIs (GICv3.1): 4096 to 5119 */
#define GIC_SPI_MOST            48          /* attached at a time */
#define GIC_PRIORITY_DEFAULT    0xa0

static vm_offset_t gicd_base, gicr_base;

/* GICv2: the CPU interface, and what of the distributor is its alone */
#define GICD_V2_CTLR_ENABLE     (1u << 0)   /* the non-secure view: Group 1 forwarded */
#define GICD_ITARGETSR(n)       (0x0800 + (n))  /* a byte an interrupt: the CPU interfaces it goes to */
#define GICD_SGIR               0x0f00      /* [23:16] the CPU interfaces, [3:0] the interrupt */
#define GICD_CPENDSGIR0         0x0f10      /* SGIs 0 to 3 no longer pending: a byte each, a bit a sender */
#define GICD_V2_SIZE_LEAST      0x1000
#define GICC_CTLR               0x0000
#define GICC_CTLR_ENABLE        (1u << 0)   /* the non-secure view: Group 1 signalled, ended by one write to EOIR */
#define GICC_PMR                0x0004
#define GICC_BPR                0x0008
#define GICC_IAR                0x000c      /* [9:0] the interrupt, [12:10] who sent it, if it is an SGI */
#define GICC_EOIR               0x0010      /* ... written back whole */
#define GICC_HPPIR              0x0018      /* as IAR, nothing acknowledged */
#define GICC_SIZE_LEAST         0x1000      /* every register above; GICC_DIR, not used, is past it */

static bool        gic_v2;
static vm_offset_t gicc_base;
static uint8_t     gic_v2_target[MAX_CPUS]; /* each processor's CPU interface, as a bit; 0: it has not come up */
static uint32_t    gic_v2_phys_id[MAX_CPUS];    /* ... and the id cpu_signal() names it by */
#define GICD_TYPER              0x0004  /* [4:0] ITLinesNumber: SPIs up to 32 * (N + 1) - 1 */
#define GICD_TYPER_ESPI         (1u << 8)   /* extended SPIs, up to 32 * (ESPI_range [31:27] + 1) + 4095 */
static uint32_t gic_intid_most = 1019;  /* the last INTID the distributor has, from GICD_TYPER */
static uint32_t gic_espi_most;          /* ... and the last extended SPI; 0: it has none */
static vm_size_t   gicr_size;
static vm_offset_t gicr_cpu_base[MAX_CPUS]; /* each processor's redistributor frame */
/*
 * Its CPU interface and its redistributor's part set up (gic_v3_irq_cpu_init()), and not shut down since: a processor
 * switched off for the system's sleep (gic_v3_irq_cpu_shutdown()) and started again on waking is set up again -- it
 * was not, and with its interrupts all disabled it waited for ever for its first signal (processor_cpu_reinit()).
 */
static bool gic_cpu_up[MAX_CPUS];

/*
 * Acknowledged, not yet EOI'd; 0: none. The signal between processors is interrupt 0 and reads
 * as 0 from ICC_IAR1_EL1, hence the mark: without it a core switched off in the middle of that
 * signal (which is where every core but one is during a panic) kept it active, and with the
 * active priority still set in its CPU interface the next kernel on that core saw no interrupt
 * at all.
 */
#define GIC_IAR_TAKEN           (1ULL << 63)
static uint64_t gic_active_iar[MAX_CPUS];
uint64_t        gic_unhandled_count;
uint32_t        gic_last_unhandled;

/*
 * The attached SPIs. A slot is filled before its interrupt is enabled and emptied after it has
 * been disabled and no handler of it runs any more (busy), so the handler path reads the table
 * without a lock.
 */
struct gic_spi {
	uint32_t intid;                     /* 0: a free slot */
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint32_t busy;                      /* handlers of it running now */
	uint64_t count;
};
static struct gic_spi gic_spi[GIC_SPI_MOST];
static decl_simple_lock_data(, gic_spi_lock);

void gic_v3_irq_cpu_init(void);
void gic_v3_irq_quiesce(void);
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);
void gic_v3_irq_cpu_shutdown(void);
void gic_v3_irq_sleep_enter(void);
void gic_v3_irq_sleep_exit(void);
uint32_t gic_v3_irq_sleep_take(void);
uint64_t gic_v3_irq_sleep_pending(void);
void gic_v3_irq_signal(uint32_t phys_id);
void gic_v3_irq_signal_stop(uint32_t phys_id);

static inline uint32_t
gic_read32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
gic_write32(vm_offset_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

/* The next interrupt for this processor, now active; 1020 to 1023 in [23:0]: none. */
static uint64_t
gic_acknowledge(void)
{
	return gic_v2 ? gic_read32(gicc_base + GICC_IAR) : __builtin_arm_rsr64("ICC_IAR1_EL1");
}

/* ... whose number is this (GICv2 puts an SGI's sender above it) */
static uint32_t
gic_intid(uint64_t iar)
{
	return (uint32_t)(iar & (gic_v2 ? 0x3ff : 0xffffff));
}

/* ... and it is done with */
static void
gic_end(uint64_t iar)
{
	if (gic_v2) {
		/* (device memory is not ordered against the rest: what the handler wrote comes first) */
		__builtin_arm_dsb(DSB_SY);
		gic_write32(gicc_base + GICC_EOIR, (uint32_t)iar);
		__builtin_arm_dsb(DSB_SY);
	} else {
		__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
	}
	__builtin_arm_isb(ISB_SY);
}

/* Only interrupts of a higher priority (a lower number) than this reach the processor. */
static void
gic_priority_mask(uint32_t mask)
{
	__builtin_arm_dsb(DSB_SY);
	if (gic_v2) {
		gic_write32(gicc_base + GICC_PMR, mask);
		__builtin_arm_dsb(DSB_SY);
	} else {
		__builtin_arm_wsr64("ICC_PMR_EL1", mask);
	}
	__builtin_arm_isb(ISB_SY);
}

static void
gic_group_enable(bool on)
{
	if (gic_v2) {
		gic_write32(gicc_base + GICC_CTLR, on ? GICC_CTLR_ENABLE : 0);
		__builtin_arm_dsb(DSB_SY);
	} else {
		__builtin_arm_wsr64("ICC_IGRPEN1_EL1", on);
	}
	__builtin_arm_isb(ISB_SY);
}

/*
 * Where this processor's own interrupts (0 to 31) are set up: the second frame of its redistributor, whose registers
 * have the offsets of the distributor's. 0: it has none yet.
 */
static vm_offset_t
gic_own_base(int cpu)
{
	return gic_v2 ? gicd_base : gicr_cpu_base[cpu] != 0 ? gicr_cpu_base[cpu] + GICR_SGI_BASE : 0;
}

/*
 * This processor's CPU interface, as a bit: the targets of an interrupt that is its own read as that. (Some
 * controllers answer for some of the 32 only: the first that does is taken, as Linux's gic_get_cpumask() does.) A
 * controller with one CPU interface has no targets, they read as 0: GICD_TYPER's CPUNumber, [7:5], says that it is one.
 */
static uint8_t
gic_v2_self(void)
{
	for (unsigned intid = 0; intid < 32; intid += 4) {
		uint32_t targets = gic_read32(gicd_base + GICD_ITARGETSR(intid));

		targets |= targets >> 16;
		targets |= targets >> 8;
		if ((targets & 0xff) != 0) {
			return (uint8_t)targets;
		}
	}
	if (((gic_read32(gicd_base + GICD_TYPER) >> 5) & 7) == 0) {
		return 1;
	}
	panic("gic: v2: the distributor does not say which CPU interface cpu %d is", cpu_number());
}

/* The group of interrupts we take, in their word of IGROUPR: see gic_v3_irq_cpu_init(). */
static void
gic_group_set(vm_offset_t igroupr, uint32_t bits)
{
	uint32_t was = gic_read32(igroupr);

	gic_write32(igroupr, gic_v2 ? was & ~bits : was | bits);
}

static void
gic_mask(uint32_t intid)
{
	if (intid < 32) {
		gic_write32(gic_own_base(cpu_number()) + GICD_ICENABLER(0), 1u << intid);
	} else if (intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	} else if (intid >= GIC_INTID_ESPI_MIN && intid <= gic_espi_most) {
		gic_write32(gicd_base + GICD_ICENABLERE((intid - GIC_INTID_ESPI_MIN) / 32), 1u << (intid % 32));
	}
	/*
	 * (an extended SPI has registers of its own, which only a distributor that says it has extended SPIs has. An LPI
	 * the firmware left enabled is switched on in a table in memory, not in the distributor: it is only counted.)
	 */
}

/*
 * A software-generated interrupt for the processor with that MPIDR (its two
 * low affinity fields, as in the device tree's "reg").
 * ICC_SGI1R_EL1: Aff1 in [23:16], the interrupt in [27:24], and in [15:0] a
 * bit for every Aff0 addressed within the range of sixteen RS in [47:44] says.
 */
static void
gic_send_sgi(uint32_t phys_id, uint32_t sgi)
{
	uint64_t aff0 = phys_id & 0xff, aff1 = (phys_id >> 8) & 0xff, aff2 = (phys_id >> 16) & 0xff;

	if (gic_v2) {
		/* (one that has not come up has no number yet, and nothing it could take the signal with) */
		for (unsigned i = 0; i < MAX_CPUS; i++) {
			uint8_t target = os_atomic_load(&gic_v2_target[i], acquire);

			if (target != 0 && gic_v2_phys_id[i] == phys_id) {
				__builtin_arm_dsb(DSB_SY);      /* what the signal is about is written first */
				gic_write32(gicd_base + GICD_SGIR, (uint32_t)target << 16 | sgi);
				return;
			}
		}
		return;
	}
	/* (Aff2 in [39:32]: cluster affinity level 2) */
	/* (an Aff0 of 16 or more: its range of sixteen in RS, else the signal goes to another core, or to none) */
	__builtin_arm_wsr64("ICC_SGI1R_EL1", ((aff0 >> 4) << 44) | ((uint64_t)sgi << 24) | (aff2 << 32) | (aff1 << 16) |
	    (1ULL << (aff0 & 15)));
	__builtin_arm_isb(ISB_SY);
}

/* The platform's half of cpu_signal(): interrupt that processor (GenericARMCPU::signalCPU()). */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_SIGNAL);
}

void
gic_v3_irq_signal_stop(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_STOP);
}

/* An SPI that a driver has attached: its handler called. false: nobody has it. */
static bool
gic_spi_handle(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];

		if (os_atomic_load(&spi->intid, acquire) == intid) {
			/*
			 * (sequentially consistent, as gic_v3_spi_detach()'s two: each side writes one word and then
			 * reads the other's, and with acquire and release alone both reads may come before the other
			 * side's write -- the handler called after detach has returned)
			 */
			os_atomic_inc(&spi->busy, seq_cst);
			if (os_atomic_load(&spi->intid, seq_cst) == intid) {
				spi->count++;
				spi->handler(spi->context, intid);
			}
			os_atomic_dec(&spi->busy, release);
			return true;
		}
	}
	return false;
}

static void
gic_distributor_settle(void)
{
	while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		/* wait for the change to take effect */
	}
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		gic_distributor_settle();
	}
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	}
}

/*
 * A driver takes an SPI: edge- or level-triggered, Group 1, the default priority, routed to the
 * processor this runs on, and enabled. The handler runs in interrupt context, with interrupts off,
 * before the interrupt is ended; for a level-triggered one it has to quiet the source or mask the
 * interrupt (gic_v3_spi_mask()). Thread context.
 */
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	struct gic_spi *slot = NULL;
	uint32_t config;

	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN || intid > gic_intid_most ||
	    handler == NULL) {
		return KERN_INVALID_ARGUMENT;   /* (past the distributor's lines: never raised, and its registers ignore writes) */
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			simple_unlock(&gic_spi_lock);
			return KERN_NAME_EXISTS;
		}
		if (slot == NULL && gic_spi[i].intid == 0 && gic_spi[i].busy == 0) {
			slot = &gic_spi[i];
		}
	}
	if (slot == NULL) {
		simple_unlock(&gic_spi_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;
	os_atomic_store(&slot->intid, intid, release);

	/*
	 * (the group, its mode and the trigger are bits in words that 32, or 16, interrupts share: read, changed and written
	 * back under the lock, so that two drivers attaching at once on two processors do not undo each other's)
	 */
	gic_v3_spi_mask(intid);
	gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_ICACTIVER(intid / 32), 1u << (intid % 32));
	gic_group_set(gicd_base + GICD_IGROUPR(intid / 32), 1u << (intid % 32));
	if (!gic_v2) {
		gic_write32(gicd_base + GICD_IGRPMODR(intid / 32), gic_read32(gicd_base + GICD_IGRPMODR(intid / 32)) & ~(1u << (intid % 32)));
	}
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = GIC_PRIORITY_DEFAULT;
	config = gic_read32(gicd_base + GICD_ICFGR(intid / 16)) & ~(3u << (intid % 16 * 2));
	gic_write32(gicd_base + GICD_ICFGR(intid / 16), config | (edge ? 2u : 0u) << (intid % 16 * 2));
	if (gic_v2) {
		*(volatile uint8_t *)(gicd_base + GICD_ITARGETSR(intid)) = gic_v2_self();
	} else {
		/* GICD_IROUTER: Aff3 in [39:32], Aff2.Aff1.Aff0 in [23:0]; bit 31 (any processor) clear */
		*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = (mpidr & 0xff00000000ull) | (mpidr & 0xffffff);
	}
	simple_unlock(&gic_spi_lock);
	gic_distributor_settle();
	gic_v3_spi_unmask(intid);
	return KERN_SUCCESS;
}

/* ... and gives it back: disabled, nothing pending, and no handler of it running when this returns. */
void
gic_v3_spi_detach(uint32_t intid)
{
	gic_v3_spi_mask(intid);
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			os_atomic_store(&gic_spi[i].intid, 0, seq_cst);
			while (os_atomic_load(&gic_spi[i].busy, seq_cst) != 0) {
				/* a handler of it on another processor is finishing */
			}
		}
	}
}

/* How many have arrived since it was attached. */
uint64_t
gic_v3_spi_count(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			return gic_spi[i].count;
		}
	}
	return 0;
}

/*
 * Boot-arg irq_slow=US (0: not looked at): a line for each interrupt whose handling took longer than that, and which it
 * was. A processor in one does nothing else: a handler of 6 ms was a picture lost for whatever thread was on it.
 */
static TUNABLE(uint32_t, irq_slow, "irq_slow", 0);
extern void hakios_tl(const char *fmt, ...) __printflike(1, 2);

static void
gic_say_slow(uint64_t since, uint32_t intid)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	if (ns >= irq_slow * NSEC_PER_USEC) {
		hakios_tl("irq: %u took %llu us on core %d\n", intid, ns / NSEC_PER_USEC, cpu_number());
	}
}

/* This processor's own interrupts, as the controller has them (kern.hakios.knock: arch/arm64/kernel/prof.c) */
void
gic_v3_irq_say_own(void)
{
	const int cpu = cpu_number();
	const vm_offset_t own = gic_own_base(cpu);

	if (own != 0) {
		hakios_tl("gic: core %d: enabled %08x, pending %08x, active %08x, first priorities %08x, group %08x; it is %02x, id %x; of %u\n",
		    cpu, gic_read32(own + GICD_ISENABLER(0)), gic_read32(own + GICD_ICPENDR(0)), gic_read32(own + GICD_ICACTIVER(0)),
		    gic_read32(own + GICD_IPRIORITYR(0)), gic_read32(own + GICD_IGROUPR(0)), gic_v2_target[cpu], gic_v2_phys_id[cpu],
		    ml_get_cpu_count());
	}
}

static void
gic_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	int cpu = cpu_number();

	for (;;) {
		uint64_t iar = gic_acknowledge();
		uint32_t intid = gic_intid(iar);

		/*
		 * (only 1020 to 1023 mean there is nothing to take: an extended SPI or an LPI above them has
		 * been acknowledged like any other interrupt, and left without its end it would hold off
		 * everything of its priority and below -- the timer and the signals between processors)
		 */
		if (intid >= GIC_INTID_SPURIOUS_MIN && intid <= GIC_INTID_SPURIOUS_MOST) {
			break;
		}
		const uint64_t since = irq_slow != 0 ? mach_absolute_time() : 0;

		gic_active_iar[cpu] = iar | GIC_IAR_TAKEN;

#if defined(GENERIC_PSCI_SMP)
		if (__improbable(psci_smp_ending())) {
			psci_smp_stop_here();   /* (whatever this interrupt was) */
		}
#endif

		if (intid == GIC_INTID_VTIMER) {
			/* same sequence as the FIQ path in sleh_fiq() */
			getCpuDatap()->cpu_decrementer = -1; /* Large */
			rtclock_intr(TRUE);
		} else if (intid == GIC_SGI_SIGNAL) {
			cpu_signal_handler();
		} else if (intid == GIC_SGI_STOP) {
			/* comes back only if nobody has in fact asked for that */
			psci_smp_stop_here();
		} else if (intid >= GIC_INTID_SPI_MIN && gic_spi_handle(intid)) {
			/* a driver's */
		} else {
			/* nobody owns this interrupt yet: keep it from storming */
			gic_mask(intid);
			gic_unhandled_count++;
			gic_last_unhandled = intid;
		}

		gic_end(iar);
		gic_active_iar[cpu] = 0;
		if (__improbable(since != 0)) {
			gic_say_slow(since, intid);
		}
	}
}

/*
 * Leave the controller in a state another environment can take over from:
 * finish any interrupt that this processor acknowledged but did not complete.
 * Used when control goes back to the boot loader (see loader_return.c), and
 * by a processor that is about to be switched off for that (psci_smp.c).
 */
void
gic_v3_irq_quiesce(void)
{
	int cpu;

	if (gicd_base == 0) {
		return;         /* as early as this there is no interrupt, nor a cpu number to ask for */
	}
	cpu = cpu_number();
	/* (what drivers had of the shared interrupts goes with this kernel: none of them may fire under the loader) */
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t intid = gic_spi[i].intid;

		if (intid != 0) {
			gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		}
	}
	if (gic_active_iar[cpu] != 0) {
		gic_end(gic_active_iar[cpu] & ~GIC_IAR_TAKEN);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * This processor is leaving: the firmware is about to be asked to switch it off (psci_smp_cpu_off(), the boot processor
 * in the loader's stub when the kernel has a core of its own, and each other one for the system's sleep). Nothing may be
 * left that could interrupt it. The redistributor outlives the core, and so does what is pending in it: the "stop" signal
 * that reached a core whose interrupts were off (every core is in that state while another one panics), or its timer. A
 * core asked to go with an interrupt pending and the CPU interface still passing it on does not go cleanly, and the next
 * kernel that is started on it hangs.
 *
 * Only this processor's part: the drivers' shared interrupts are the system's, and go with it (gic_v3_irq_quiesce(), by
 * whoever ends it). A core that went to sleep took them all with it, and the system woke without its storage's, its
 * screen's or its touch's.
 */
void
gic_v3_irq_cpu_shutdown(void)
{
	vm_offset_t own;
	int cpu;

	if (gicd_base == 0) {
		return;
	}
	cpu = cpu_number();
	if (gic_active_iar[cpu] != 0) {
		gic_end(gic_active_iar[cpu] & ~GIC_IAR_TAKEN);
		gic_active_iar[cpu] = 0;
	}
	own = gic_own_base(cpu);
	if (own != 0) {
		gic_write32(own + GICD_ICENABLER(0), 0xffffffffu);
		gic_write32(own + GICD_ICPENDR(0), 0xffffffffu);
		if (gic_v2) {
			gic_write32(own + GICD_CPENDSGIR0, 0xffffffffu);
		}
		gic_write32(own + GICD_ICACTIVER(0), 0xffffffffu);
	}
	gic_group_enable(false);
	gic_cpu_up[cpu_number()] = false;      /* started again (the system's wake), it is set up again */
}

/* the distance between redistributors when the device tree gives one (redistributor-stride), else 0 */
static uint64_t gicr_stride;

/*
 * The system's sleep, on the boot processor alone (osfmk/arm64/psci_smp.c psci_smp_sleep_boot_cpu()): of its interrupts
 * only its own virtual timer may wake it, which it sets itself to look at the power button and the clock. Every other
 * interrupt -- the devices', the other processors' signals -- has the default priority, which the priority mask then
 * holds back: it stays pending in the distributor and is taken once the system is awake, and the processor's WFI is not
 * ended by it meanwhile (it would be, whatever PSTATE masks, by anything the CPU interface signals).
 */
#define GIC_PRIORITY_SLEEP_TIMER        0x00
#define GIC_PRIORITY_SLEEP_MASK         0x40

void
gic_v3_irq_sleep_enter(void)
{
	vm_offset_t own = gic_own_base(cpu_number());

	if (own != 0) {
		*(volatile uint8_t *)(own + GICD_IPRIORITYR(GIC_INTID_VTIMER)) = GIC_PRIORITY_SLEEP_TIMER;
	}
	gic_priority_mask(GIC_PRIORITY_SLEEP_MASK);
}

void
gic_v3_irq_sleep_exit(void)
{
	vm_offset_t own = gic_own_base(cpu_number());

	if (own != 0) {
		*(volatile uint8_t *)(own + GICD_IPRIORITYR(GIC_INTID_VTIMER)) = GIC_PRIORITY_DEFAULT;
	}
	gic_priority_mask(0xff);
}

/* Asleep, with interrupts off: the one that ended the WFI taken and ended, its number returned; 1020 or more: none. */
uint32_t
gic_v3_irq_sleep_take(void)
{
	uint64_t iar = gic_acknowledge();
	uint32_t intid = gic_intid(iar);

	if (intid < GIC_INTID_SPURIOUS_MIN) {
		gic_end(iar);
	}
	return intid;
}

/* ... and the highest pending one, not taken */
uint64_t
gic_v3_irq_sleep_pending(void)
{
	return gic_v2 ? gic_read32(gicc_base + GICC_HPPIR) : __builtin_arm_rsr64("ICC_HPPIR1_EL1");
}

static vm_offset_t
gic_find_redistributor(void)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	/* GICR_TYPER[63:32] packs Aff3.Aff2.Aff1.Aff0 */
	uint32_t affinity = (uint32_t)(((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff));

	/* (by the distance from the start: a sum of addresses could wrap around) */
	for (vm_size_t at = 0; gicr_size >= GICR_FRAME_SIZE && at <= gicr_size - GICR_FRAME_SIZE;) {
		uint64_t typer = *(volatile uint64_t *)(gicr_base + at + GICR_TYPER);
		vm_size_t step;

		if ((uint32_t)(typer >> 32) == affinity) {
			return gicr_base + at;
		}
		if (typer & GICR_TYPER_LAST) {
			break;
		}
		step = gicr_stride ? gicr_stride : (typer & GICR_TYPER_VLPIS) ? 2 * GICR_FRAME_SIZE : GICR_FRAME_SIZE;
		if (step > gicr_size - at) {
			break;
		}
		at += step;
	}
	panic("gic: no redistributor for MPIDR 0x%llx", mpidr);
}

/* Per-CPU bring-up: every processor calls this for itself, the boot processor first. */
void
gic_v3_irq_cpu_init(void)
{
	int cpu = cpu_number();
	vm_offset_t gicr = 0, own;
	uint32_t mine = 1u << GIC_INTID_VTIMER;

	/*
	 * (the device tree's node is read once, by the boot processor; the rest is done every time a
	 * processor comes up, also one that the firmware switched off (gic_v3_irq_cpu_shutdown()) and
	 * has started again: its CPU interface and its redistributor were left with everything off)
	 */
	if (gicd_base == 0) {
		DTEntry entry;
		void const *prop;
		unsigned int prop_size;

		if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
		    SecureDTGetProperty(entry, "reg", &prop, &prop_size) != kSuccess ||
		    prop_size < 4 * sizeof(uint64_t)) {
			panic("gic: no usable /arm-io/gic node in the device tree");
		}
		uint64_t const *reg = prop;
		uint64_t soc_base = pe_arm_get_soc_base_phys(), gicd_phys, gicr_phys, end;

		gic_v2 = SecureDTGetProperty(entry, "compatible", &prop, &prop_size) == kSuccess &&
		    prop_size >= sizeof("arm,gic-400") && strncmp(prop, "arm,gic-400", sizeof("arm,gic-400")) == 0;

		/*
		 * (a distributor smaller than its registers, or a place that wraps around, is refused rather than
		 * written past; a stride that is not a whole number of 64 KB frames, at least the two every
		 * redistributor has, would have the walk read in the middle of frames: it is not used)
		 */
		if (reg[1] < (gic_v2 ? GICD_V2_SIZE_LEAST : GICD_SIZE_LEAST) || (gic_v2 && reg[3] < GICC_SIZE_LEAST) ||
		    __builtin_add_overflow(soc_base, reg[0], &gicd_phys) ||
		    __builtin_add_overflow(gicd_phys, reg[1], &end) || __builtin_add_overflow(soc_base, reg[2], &gicr_phys) ||
		    __builtin_add_overflow(gicr_phys, reg[3], &end)) {
			panic("gic: the device tree's /arm-io/gic reg is unusable: distributor 0x%llx size 0x%llx, "
			    "redistributors or CPU interface 0x%llx size 0x%llx", reg[0], reg[1], reg[2], reg[3]);
		}
		simple_lock_init(&gic_spi_lock, 0);
		gicd_base = ml_io_map(gicd_phys, reg[1]);
		gicr_base = ml_io_map(gicr_phys, reg[3]);
		gicr_size = reg[3];
		if (gic_v2) {
			gicc_base = gicr_base;
		}
		if (!gic_v2 && SecureDTGetProperty(entry, "redistributor-stride", &prop, &prop_size) == kSuccess &&
		    prop_size >= sizeof(uint64_t)) {
			uint64_t stride = *(uint64_t const *)prop;

			if (stride == 0 || (stride % 0x10000 == 0 && stride >= GICR_FRAME_SIZE)) {
				gicr_stride = stride;
			} else {
				kprintf("gic: redistributor-stride 0x%llx is not a multiple of 64 KB of at least 128 KB: not used\n",
				    stride);
			}
		}
		if (gicd_base == 0 || gicr_base == 0) {
			panic("gic: cannot map the distributor and the redistributors or CPU interface");
		}
		{
			uint32_t typer = gic_read32(gicd_base + GICD_TYPER), lines = typer & 0x1f, most = 32 * (lines + 1) - 1;

			gic_intid_most = most < GIC_INTID_SPURIOUS_MIN - 1 ? most : GIC_INTID_SPURIOUS_MIN - 1;
			if (!gic_v2 && (typer & GICD_TYPER_ESPI)) {
				gic_espi_most = GIC_INTID_ESPI_MIN - 1 + 32 * ((typer >> 27) + 1);
			}
		}
	} else if (gic_cpu_up[cpu]) {
		return;                 /* already set up, and not shut down since */
	}

	if (gic_v2) {
		goto own_interrupts;    /* no system registers, no redistributor */
	}

	/* System-register CPU interface */
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | 1);
	__builtin_arm_isb(ISB_SY);

	/* (where its redistributor is does not change: looked for once) */
	if (gicr_cpu_base[cpu] == 0) {
		gicr_cpu_base[cpu] = gic_find_redistributor();
	}
	gicr = gicr_cpu_base[cpu];

	uint32_t waker = gic_read32(gicr + GICR_WAKER);
	if (waker & (GICR_WAKER_PROCSLEEP | GICR_WAKER_CHILDASLEEP)) {
		gic_write32(gicr + GICR_WAKER, waker & ~GICR_WAKER_PROCSLEEP);
		while (gic_read32(gicr + GICR_WAKER) & GICR_WAKER_CHILDASLEEP) {
			/* spin until the redistributor is awake */
		}
	}

own_interrupts:
	own = gic_own_base(cpu);

	/*
	 * The interrupts between processors, where there is more than one. A core that an earlier
	 * kernel switched off in the middle of one (a return to the boot loader, started again
	 * since) may still have it marked active, and would then never see another.
	 */
	if (ml_get_cpu_count() > 1) {
		uint32_t sgis = (1u << GIC_SGI_SIGNAL) | (1u << GIC_SGI_STOP);

		gic_write32(own + GICD_ICACTIVER(0), sgis);
		/* ... or one that it never took (a GICv2's SGIs have registers of their own for that, a byte each) */
		gic_write32(own + (gic_v2 ? GICD_CPENDSGIR0 : GICD_ICPENDR(0)), gic_v2 ? 0xffffffffu : sgis);
		*(volatile uint8_t *)(own + GICD_IPRIORITYR(GIC_SGI_SIGNAL)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(own + GICD_IPRIORITYR(GIC_SGI_STOP)) = GIC_PRIORITY_DEFAULT;
		mine |= sgis;
	}

	/*
	 * Virtual timer PPI (and those): Group 1 (IRQ), default priority, enabled. A GICv2 has its groups for the secure
	 * side alone: written here they are ignored, and what we have is what CTLR's bit 0 lets through. Where there is no
	 * secure side (QEMU's), that bit is Group 0's: there they have to be of it, or none would ever arrive.
	 */
	gic_group_set(own + GICD_IGROUPR(0), mine);
	if (!gic_v2) {
		gic_write32(own + GICD_IGRPMODR(0), gic_read32(own + GICD_IGRPMODR(0)) & ~mine);
	}
	*(volatile uint8_t *)(own + GICD_IPRIORITYR(GIC_INTID_VTIMER)) = GIC_PRIORITY_DEFAULT;
	gic_write32(own + GICD_ISENABLER(0), mine);

	/* Distributor: affinity routing, Group 1 enabled (normally already so) */
	uint32_t ctlr = gic_read32(gicd_base + GICD_CTLR);
	if (gic_v2) {
		gic_write32(gicd_base + GICD_CTLR, ctlr | GICD_V2_CTLR_ENABLE);
	} else if ((ctlr & (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) != (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) {
		gic_write32(gicd_base + GICD_CTLR, ctlr | GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS);
		while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
			/* wait for the write to take effect */
		}
	}

	/*
	 * CPU interface: accept all priorities, no preemption grouping, Group 1 on. And no priority
	 * active: a core that the firmware switches off and on again need not lose that, and a
	 * kernel that left in the middle of an interrupt without ending it would leave this one
	 * waiting for an end that never comes.
	 */
	if (gic_v2) {
		gic_write32(gicc_base + GICC_BPR, 0);
		/*
		 * (from the register, not from cpu_phys_id: the boot processor comes here before that is filled in. Named 0
		 * and being 4, it was never found: no signal of another processor reached it unless it slept and woke by
		 * itself -- whatever thread was on it could not be interrupted, and what it was wanted for waited)
		 */
		gic_v2_phys_id[cpu] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffff);
		os_atomic_store(&gic_v2_target[cpu], gic_v2_self(), release);
	} else {
		__builtin_arm_wsr64("ICC_AP1R0_EL1", 0);
		__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	}
	gic_priority_mask(0xff);
	gic_group_enable(true);
	gic_cpu_up[cpu] = true;

	ml_install_interrupt_handler(NULL, 0, NULL, gic_irq_handler, NULL);
	if (gic_v2) {
		kprintf("gic: v2, distributor %p, cpu %d is CPU interface bit 0x%x, virtual timer on PPI %d\n",
		    (void *)gicd_base, cpu, gic_v2_target[cpu], GIC_INTID_VTIMER);
		return;
	}
	kprintf("gic: v3, distributor %p, cpu %d's redistributor %p, virtual timer on PPI %d\n",
	    (void *)gicd_base, cpu, (void *)gicr, GIC_INTID_VTIMER);
}

#endif /* GENERIC_GIC_V3_IRQ */
