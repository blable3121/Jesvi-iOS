/*
 * The Mali-G77 of the Exynos 990 (S20 and Note20 series): Arm's Valhall, driven through its job manager (mali=1).
 *
 * This file has the hardware: power, the address spaces, the two job slots and what is to be done when a job goes wrong.
 * Programs reach it through the service HakiosMali (iokit/Kernel/BoardMali.cpp); the interface is sys/board/mali.h.
 *
 * Every program has an address space of its own, so no shader reaches another program's memory. The chip holds eight
 * at a time; they are lent out, the one unused longest going first.
 *
 * Both job slots work at once, pixels on slot 0 and vertices, tiling and compute on slot 1. Each holds the job it runs and
 * the next, which it starts by itself: between two jobs the GPU does not wait for a processor. What follows is started
 * in the interrupt. Programs take turns, the window server before all others: another program's pixels that are being drawn
 * when it comes stop at the next tile, and go on from there once it has had its turn.
 *
 * With nothing to do for mali_idle_ms its power is switched off, as Samsung's kernel does; an idle GPU with its power on
 * kept the phone warm. A pass given meanwhile waits for the power, about a millisecond.
 *
 *   mali=1            the GPU for the system
 *   mali_idle_ms=N    how long it stays on with nothing to do (100; 0: always on)
 *   mali_job_ms=N     how long one chain may take before it is stopped (2000)
 *   mali_pause=0      the window server waits for the pixels that are being drawn
 *
 * The registers are those of Linux's panfrost and of Arm's published driver, the power sequence that of Samsung's
 * published kernel (cal-if's embedded_g3d); the code is this project's own. Of revision r0p1's faults these matter here:
 *
 *   TTRX_2968, 3162   a bit of SHADER_CONFIG
 *   TTRX_3485         shader cores just given power hang later unless a job without effect is run on them first
 *   TTRX_3076         after a bus fault later jobs may hang: the GPU is reset
 *   TTRX_921          the L2 cache is written out before the shader cores lose power
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/mali.h>
#include <sys/systm.h>
#include <vm/vm_kern_xnu.h>

#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern void hakios_exynos_rests(uint32_t home);         /* (board/exynos_cores.c: the clocks of a part that has its power back) */
extern void hakios_display_poll_settle(void);           /* (iokit/MiniIOMobileFramebuffer.cpp: what is on the panel, looked at) */

/* ---- registers ---------------------------------------------------------------------------------------------- */

#define PMU                     0x15860000u
#define PMU_SIZE                0x10000u
#define PMU_G3D_CONFIGURATION   0x2200u         /* bit 0: power wanted */
#define PMU_G3D_STATUS          0x2204u         /* bit 0: power there */
#define PMU_G3D_OUT_SET         (0x2220u + 0xc000u)     /* (the alias that sets bits) */
#define CMU_TOP                 0x1a330000u
#define PLL_G3D_CON0            0x100u          /* bit 4: the PLL's own clock, not the crystal's */
#define PLL_G3D_CON1            0x104u
#define PLL_G3D_CON3            0x10cu          /* M 25:16, P 13:8, S 2:0, from 26 MHz */
#define CMU_G3D                 0x18400000u
#define G3D_MUX_USER            0x600u          /* bit 4: the PLL */
#define SYSREG_G3D              0x18420000u
#define SYSREG_COHERENCY        0x400u          /* what of it there is, for the GPU to find: bit 0 ACE-Lite, bit 1 ACE */
#define SMC_POWER_DOMAIN        0x82000410u     /* the secure side sets its bus protection up again */
#define SMC_POWER_DOMAIN_G3D    0x18410204u

#define GPU                     0x18500000u
#define GPU_SIZE                0x5000u
#define GPU_ID                  0x000u
#define GPU_L2_FEATURES         0x004u
#define GPU_CORE_FEATURES       0x008u
#define GPU_TILER_FEATURES      0x00cu
#define GPU_MEM_FEATURES        0x010u
#define GPU_MMU_FEATURES        0x014u
#define GPU_AS_PRESENT          0x018u
#define GPU_INT_RAWSTAT         0x020u
#define GPU_INT_CLEAR           0x024u
#define GPU_INT_MASK            0x028u
#define GPU_COMMAND             0x030u
#define   GPU_SOFT_RESET        1u
#define   GPU_HARD_RESET        2u
#define   GPU_CLEAN_CACHES      8u
#define   GPU_IRQ_RESET         (1u << 8)
#define   GPU_IRQ_CLEANED       (1u << 17)
#define GPU_LATEST_FLUSH_ID     0x038u
#define GPU_COHERENCY_FEATURES  0x300u          /* bit 0: ACE-Lite: it sees the processors' caches, they do not see its own */
#define GPU_COHERENCY_ENABLE    0x304u          /* before the L2 cache has power */
#define   COHERENCY_ACE_LITE    0u
#define   COHERENCY_NONE        31u
#define GPU_AFBC_FEATURES       0x04cu
#define GPU_MAX_THREADS         0x0a0u
#define GPU_MAX_WORKGROUP       0x0a4u
#define GPU_MAX_BARRIER         0x0a8u
#define GPU_THREAD_FEATURES     0x0acu
#define GPU_TEXTURE_FEATURES(n) (0x0b0u + 4 * (n))
#define GPU_TLS_ALLOC           0x310u
#define GPU_JM_CONFIG           0xf00u
#define   JM_IDVS_GROUP_SIZE    (0xfu << 16)
#define GPU_SHADER_CONFIG       0xf04u
#define   SC_VAR_ALGORITHM      (1u << 29)
/* shader cores, tiler and L2: what there is, what has power, what is on its way, and the wish for each */
enum { SHADERS = 0x00, TILER = 0x10, L2 = 0x20 };
#define PRESENT(what)           (0x100u + (what))
#define READY(what)             (0x140u + (what))
#define POWER_ON(what)          (0x180u + (what))
#define POWER_OFF(what)         (0x1c0u + (what))
#define POWER_MOVING(what)      (0x200u + (what))

#define JOB_INT_RAWSTAT         0x1000u         /* bit n: slot n is through with a chain; bit 16 + n: it failed */
#define JOB_INT_CLEAR           0x1004u
#define JOB_INT_MASK            0x1008u
#define JOB_INT_STATE           0x1010u         /* as of the last clear. bit n: slot n runs one; bit 16 + n: it has a next */
#define SLOT(n, r)              (0x1800u + (n) * 0x80u + (r))
#define JS_TAIL                 0x08u           /* the job it is at */
#define JS_COMMAND              0x20u
#define JS_STATUS               0x24u
#define JS_HEAD_NEXT            0x40u
#define JS_AFFINITY_NEXT        0x50u
#define JS_CONFIG_NEXT          0x58u
#define JS_COMMAND_NEXT         0x60u
#define JS_FLUSH_ID_NEXT        0x70u
#define   JS_NOP                0u
#define   JS_START              1u
#define   JS_HARD_STOP          3u
#define   JS_PAUSE(flag)        (4u + 2u * (flag))      /* at the next tile, if it is the chain of that flag */
#define   JS_CHAIN_FLAG         (1u << 11)
#define   JS_START_FLUSH        (3u << 8)       /* clean and invalidate ... */
#define   JS_FLUSH_REDUCTION    (1u << 14)      /* ... unless that has been done since JS_FLUSH_ID was read */
#define   JS_END_CLEAN          (1u << 12)
#define   JS_NO_DESCRIPTOR_BACK (1u << 15)
#define   JS_PRIORITY           (8u << 16)
#define STATUS_PAUSED           0x03u           /* JS_TAIL has where it is to go on */
#define STATUS_TERMINATED       0x04u
#define STATUS_BUS_FAULT        0x48u

#define MMU_INT_RAWSTAT         0x2000u         /* bit n: address space n had a page fault; bit 16 + n: a bus error */
#define MMU_INT_CLEAR           0x2004u
#define MMU_INT_MASK            0x2008u
#define AS(n, r)                (0x2400u + (n) * 0x40u + (r))
#define AS_TRANSTAB             0x00u
#define AS_MEMATTR              0x08u
#define AS_LOCKADDR             0x10u
#define AS_COMMAND              0x18u
#define   AS_UPDATE             1u
#define   AS_LOCK               2u
#define   AS_FLUSH_PT           4u
#define   AS_FLUSH_MEM          5u
#define AS_FAULTSTATUS          0x1cu
#define AS_FAULTADDRESS         0x20u
#define AS_STATUS               0x28u           /* bit 0: at work */
#define AS_TRANSCFG             0x30u
#define   AS_UNMAPPED           1u
/* 4 KB pages in AArch64's format, 48 bits of address; the tables read through the L2 cache, and kept there */
#define   AS_AARCH64_4K         (6u | (55 - 48) << 6 | 2u << 24 | 1u << 30)
#define MEMORY_CACHED           0x8d8d8d8du     /* write-back in the GPU's L2, a line taken on a write as well */
#define LOCK_BITS_LEAST         15              /* 32 KB */

#define PTE_TABLE               3ull
#define PTE_PAGE                (3ull | 1ull << 6 | 3ull << 8 | 1ull << 10 | 1ull << 11)
                                                /* valid, for programs, shared between the cores, accessed, not global */
#define PTE_READ_ONLY           (2ull << 6)
#define PTE_SHARED_MASK         (3ull << 8)
#define PTE_SHARED              (2ull << 8)     /* with the processors too */
#define PTE_NO_CODE             (1ull << 54)

#define INTID_JOB               (32 + 0x12d)
#define INTID_MMU               (32 + 0x12e)

static vm_offset_t pmu, cmu_top, cmu_g3d, sysreg, gpu;

static inline uint32_t in(uint32_t reg) { return rd(gpu + reg); }
static inline void out(uint32_t reg, uint32_t value) { wr(gpu + reg, value); }
static inline uint64_t in64(uint32_t reg) { return in(reg) | (uint64_t)in(reg + 4) << 32; }

static void
out64(uint32_t reg, uint64_t value)
{
	out(reg, (uint32_t)value);
	out(reg + 4, (uint32_t)(value >> 32));
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static bool
until(vm_offset_t reg, uint32_t mask, uint32_t want, uint32_t us)
{
	uint64_t start = now_us();

	for (;;) {
		bool late = now_us() - start > us;

		if ((rd(reg) & mask) == want) {
			return true;
		}
		if (late) {
			return false;
		}
		__builtin_arm_yield();
	}
}

/* ---- programs and their passes ------------------------------------------------------------------------------ */

#define FRAGMENT                HAKIOS_MALI_FRAGMENT    /* (their numbers are the slots') */
#define VERTEX                  HAKIOS_MALI_VERTEX
#define SLOTS                   HAKIOS_MALI_CHAINS
#define PASSES                  64
#define HELD_MS                 30                      /* pixels wait for the panel this long at most */
#define HELD_LOOK_US            200                     /* ... which is looked at this often meanwhile */
#define PROGRAMS                128
#define SPACES                  16                      /* the chip's address spaces, at most */

struct pass {
	uint64_t chain[SLOTS], after[SLOTS];
	uint32_t left;                  /* bit n: its chain for slot n is not over */
	uint32_t fault;                 /* the slot's status, if one failed */
	uint32_t flush_id;
	struct hakios_mali_other others[HAKIOS_MALI_OTHERS];    /* (space NULL: none) */
	volatile const uint32_t *shown_over;    /* its pixels wait for this to be `shows` */
	uint32_t shows;
	uint64_t held_since;            /* when nothing but that was left to wait for, us; 0: not yet */
	uint32_t what;                  /* HAKIOS_MALI_WHAT */
};

struct hole {
	struct hole *next;
	uint64_t start, size;
};

struct mali_space {
	struct pass passes[PASSES];     /* number n's is passes[n % PASSES] */
	uint64_t given, done;           /* the last given; all up to `done` are over */
	uint64_t at[SLOTS];             /* the next each slot is to look at */
	volatile struct hakios_mali_shown *shown;
	int here;                       /* which of the chip's address spaces it has, -1: none */
	bool first;
	bool ended;                     /* no more passes are taken */
	int pid;
	char name[20];

	/* its GPU memory (memory_lock) */
	vm_offset_t tables;             /* level 0 at 0, level 1 at 4 KB, the four of level 2 from 16 KB on: 4 GB of addresses */
	uint64_t *leaves[512];          /* level 3, four tables a kernel page: 8 MB of addresses each */
	struct hole *holes;             /* what of its addresses is free, in order */
};

#define TABLES_SIZE             (2 * PAGE_SIZE)
#define LEVEL1(s)               ((uint64_t *)((s)->tables + 4096))
#define LEVEL2(s)               ((uint64_t *)((s)->tables + PAGE_SIZE))
#define LEAF_SHIFT              23
#define ADDRESSES_START         0x2000000ull    /* as Linux: 32 MB to 4 GB */
#define ADDRESSES_END           0x100000000ull
#define CODE_LINE               24              /* a shader's program counter wraps every 16 MB */

static LCK_GRP_DECLARE(mali_group, "hakios-mali");
/* the chip and everything of the passes; taken with interrupts off, as the interrupt takes it too */
static LCK_SPIN_DECLARE(gpu_lock, &mali_group);
static LCK_MTX_DECLARE(memory_lock, &mali_group);

static struct mali_space *programs[PROGRAMS];
static unsigned turn[SLOTS][2];                 /* whose the slot's last job was, of the first and of the others */

struct job {
	struct mali_space *space;       /* NULL: none */
	uint64_t pass;
	uint32_t flag;                  /* 0 and 1 by turns: a pause for one that is just over does not hit the next */
};
static struct slot {
	struct job runs, next;
	uint64_t since;                 /* when `runs` began, us */
	bool stopping, pausing;
	uint32_t flag;                  /* the last chain's */
} slots[SLOTS];

static struct chip_space {
	struct mali_space *owner;
	unsigned jobs;                  /* of its owner's in the slots */
	uint64_t used;
	bool dead;                      /* taken away after a fault: set up again before its next job */
} spaces[SPACES];

static struct hakios_mali_info chip;
static uint32_t space_mask;
static bool on;                                 /* the chip has power and is set up: its registers may be touched */
static bool stuck;                              /* nothing more is started until it has been reset */
static bool lost;                               /* it does not come back: every pass fails */
static bool kicked;                             /* the thread has something to look at */
static bool resting;                            /* it sleeps as long as nothing is given to the GPU */
static bool reachable;                          /* (for the run's end: its registers answer) */
static uint64_t quiet_since;
static uint32_t idle_ms = 100, job_ms = 2000, pause_wanted = 1;
static uint32_t pauses;                         /* how often a chain made way */
static uint32_t coherent_wanted = 1;            /* mali_coherent=0: as if it could not be */
static bool coherent;                           /* ... and try_shared() found it to be so */
static struct mali_space *own;                  /* the kernel's */
static int work;                                /* what the thread sleeps on */
static int held;                                /* a pass waits for the panel: what the thread that looks at it sleeps on */

/* what the interrupt saw, for the thread to say */
static struct note {
	const char *what;
	char name[20];
	int pid;
	unsigned slot;
	uint64_t pass, address;
	uint32_t status;
} notes[8];
static unsigned notes_made, notes_said;

/* gpu_log=1: every chain that is over, for log_loop */
static uint32_t gpu_log;
static struct ran {
	uint64_t began;
	uint32_t us, what, pass, held;          /* held: how long it waited for the panel to let go of its picture, us */
	uint8_t slot;
	char name[15];
} ran[1024];
static unsigned ran_made;

static boolean_t
hold(void)
{
	boolean_t was = ml_set_interrupts_enabled(FALSE);

	lck_spin_lock(&gpu_lock);
	return was;
}

static void
let_go(boolean_t was)
{
	lck_spin_unlock(&gpu_lock);
	ml_set_interrupts_enabled(was);
}

static struct pass *pass_of(struct mali_space *s, uint64_t n) { return &s->passes[n % PASSES]; }

static void
kick(void)
{
	kicked = true;
	thread_wakeup((event_t)&work);
}

static void
note(const char *what, const struct mali_space *s, unsigned slot, uint64_t pass, uint32_t status, uint64_t address)
{
	struct note *n = &notes[notes_made % 8];

	if (notes_made - notes_said < 8) {
		*n = (struct note){ .what = what, .pid = s != NULL ? s->pid : 0, .slot = slot, .pass = pass, .status = status,
			            .address = address };
		strlcpy(n->name, s != NULL ? s->name : "nobody", sizeof(n->name));
		notes_made++;
	}
	kick();
}

/* ---- the chip's address spaces (gpu_lock) ------------------------------------------------------------------- */

static bool
space_command(unsigned n, uint32_t command)
{
	if (!until(gpu + AS(n, AS_STATUS), 1, 0, 20000)) {
		stuck = true;
		note("an address space that does not answer", spaces[n].owner, n, 0, in(AS(n, AS_STATUS)), 0);
		return false;
	}
	out(AS(n, AS_COMMAND), command);
	return true;
}

/* What the chip has cached of [start, end) is forgotten, its data written out first with AS_FLUSH_MEM. */
static void
space_flush(unsigned n, uint64_t start, uint64_t end, uint32_t command)
{
	/* (it takes a power of two, aligned to itself) */
	unsigned bits = 64 - (unsigned)__builtin_clzll(start ^ (end - 1));

	bits = MAX(bits, LOCK_BITS_LEAST);
	out64(AS(n, AS_LOCKADDR), (bits > 63 ? 0 : start >> bits << bits) | (bits - 1));
	if (space_command(n, AS_LOCK) && space_command(n, command)) {
		(void)until(gpu + AS(n, AS_STATUS), 1, 0, 20000);
	}
}

static void
space_set(unsigned n, struct mali_space *s)
{
	spaces[n] = (struct chip_space){ .owner = s };
	s->here = (int)n;
	out64(AS(n, AS_TRANSTAB), kvtophys(s->tables));
	out(AS(n, AS_MEMATTR), MEMORY_CACHED);
	out(AS(n, AS_MEMATTR) + 4, MEMORY_CACHED);
	out64(AS(n, AS_TRANSCFG), AS_AARCH64_4K);
	(void)space_command(n, AS_UPDATE);
}

/* No address of it leads anywhere: jobs that use it fail. */
static void
space_unset(unsigned n)
{
	out64(AS(n, AS_TRANSCFG), AS_UNMAPPED);
	(void)space_command(n, AS_UPDATE);
}

static void
space_take_away(unsigned n)
{
	space_flush(n, 0, 1ull << 48, AS_FLUSH_MEM);
	space_unset(n);
	spaces[n].owner->here = -1;
	spaces[n].owner = NULL;
}

/* One of them for the program, if it has none; false: all are in use. */
static bool
space_for(struct mali_space *s)
{
	int best = -1;

	if (s->here >= 0) {
		struct chip_space *mine = &spaces[s->here];

		if (mine->dead && mine->jobs != 0) {
			return false;           /* (what it had running is on its way out) */
		}
		if (mine->dead) {
			space_flush((unsigned)s->here, 0, 1ull << 48, AS_FLUSH_MEM);
			space_set((unsigned)s->here, s);
		}
		return true;
	}
	for (int n = 0; n < SPACES; n++) {
		if ((space_mask & 1u << n) && spaces[n].jobs == 0 && (best < 0 || (spaces[best].owner != NULL &&
		    (spaces[n].owner == NULL || spaces[n].used < spaces[best].used)))) {
			best = n;
		}
	}
	if (best < 0) {
		return false;
	}
	if (spaces[best].owner != NULL) {
		space_take_away((unsigned)best);
	}
	space_set((unsigned)best, s);
	return true;
}

/* ---- the job slots (gpu_lock) ------------------------------------------------------------------------------- */

static bool
idle(void)
{
	for (unsigned i = 0; i < PROGRAMS; i++) {
		if (programs[i] != NULL && programs[i]->done != programs[i]->given) {
			return false;
		}
	}
	return true;
}

/* As many of its passes as are over are counted as done, in order. */
static void
count_done(struct mali_space *s)
{
	uint64_t before = s->done;

	while (s->done < s->given && pass_of(s, s->done + 1)->left == 0) {
		s->done++;
		if (pass_of(s, s->done)->fault != 0) {
			s->shown->failed = s->done;
		}
	}
	if (s->done != before) {
		__atomic_store_n(&s->shown->done, s->done, __ATOMIC_RELEASE);
		quiet_since = now_us();
		thread_wakeup((event_t)s);
	}
}

/* How long the GPU has drawn pixels since the start, for its clock (board/exynos_clock.c): what is over, and what it is at. */
static uint64_t pixels_us;
uint64_t
hakios_mali_busy_us(void)
{
	const uint64_t since = slots[FRAGMENT].since, now = now_us();

	return pixels_us + (slots[FRAGMENT].runs.space != NULL && now > since ? now - since : 0);
}

static void
over(unsigned slot, struct job *job, uint32_t fault)
{
	struct mali_space *s = job->space;
	struct pass *p = pass_of(s, job->pass);

	if (slot == FRAGMENT) {
		pixels_us += now_us() - slots[slot].since;
	}
	if (gpu_log != 0) {
		struct ran *r = &ran[ran_made++ % (sizeof(ran) / sizeof(ran[0]))];

		*r = (struct ran){ .began = slots[slot].since, .us = (uint32_t)(now_us() - slots[slot].since), .what = p->what,
			           .pass = (uint32_t)job->pass, .slot = (uint8_t)slot,
			           .held = slot == FRAGMENT && p->held_since != 0 ? (uint32_t)(slots[slot].since - p->held_since) : 0 };
		strlcpy(r->name, s->name, sizeof(r->name));
	}
	job->space = NULL;
	spaces[s->here].jobs--;
	/* (the pixels of a pass whose vertices failed are not drawn: what they would read is half written) */
	p->left = fault != 0 ? 0 : p->left & ~(1u << slot);
	if (fault != 0) {
		p->fault = fault;
	}
	count_done(s);
}

/* The chain a slot runs is over, and it has gone on to the next by itself. */
static void
slot_step(unsigned slot, uint32_t fault)
{
	struct slot *sl = &slots[slot];

	if (sl->runs.space != NULL) {
		over(slot, &sl->runs, fault);
	}
	sl->runs = sl->next;
	sl->next.space = NULL;
	sl->since = now_us();
	sl->stopping = sl->pausing = false;
}

/* What the slot was to do next is not begun. */
static void
slot_take_back(unsigned slot)
{
	struct job *next = &slots[slot].next;

	if (next->space != NULL) {
		spaces[next->space->here].jobs--;
		next->space->at[slot] = next->pass;
		next->space = NULL;
	}
}

/* The chain a slot runs has made way for the window server's: its turn comes again, from where it was. */
static void
slot_paused(unsigned slot, uint64_t rest)
{
	struct job *job = &slots[slot].runs;
	struct mali_space *s = job->space;

	if (rest != 0) {
		pass_of(s, job->pass)->chain[slot] = rest;
	}
	spaces[s->here].jobs--;
	s->at[slot] = job->pass;
	job->space = NULL;
	slots[slot].pausing = slots[slot].stopping = false;
	pauses++;
}

/* Whether the program's next chain for this slot can go in: all it waits for is over, or over before it on this very slot. */
static bool
ready(struct mali_space *s, unsigned slot)
{
	const struct job *before = &slots[slot].runs;
	const struct pass *p;

	while (s->at[slot] <= s->given && !(pass_of(s, s->at[slot])->left & 1u << slot)) {
		s->at[slot]++;
	}
	if (s->at[slot] > s->given) {
		return false;
	}
	p = pass_of(s, s->at[slot]);
	if (slot == FRAGMENT && (p->left & 1u << VERTEX)) {
		return false;
	}
	for (unsigned i = 0; i < HAKIOS_MALI_OTHERS; i++) {
		if (p->others[i].space != NULL && p->others[i].space->done < p->others[i].pass) {
			return false;
		}
	}
	for (uint64_t n = s->done + 1; n <= p->after[slot]; n++) {
		uint32_t left = pass_of(s, n)->left;

		if (before->space == s && before->pass == n) {
			left &= ~(1u << slot);
		}
		if (left != 0) {
			return false;
		}
	}
	/* (last, so that the panel is looked at only while nothing else is in the way) */
	if (slot == FRAGMENT && p->shown_over != NULL && (int32_t)(*p->shown_over - p->shows) < 0) {
		struct pass *it = pass_of(s, s->at[slot]);

		it->held_since = it->held_since != 0 ? it->held_since : now_us();
		if (now_us() - it->held_since < HELD_MS * 1000ull) {
			held = 1;
			thread_wakeup((event_t)&held);
			return false;
		}
	}
	return true;
}

static struct mali_space *
whose_turn(unsigned slot)
{
	for (int first = 1; first >= 0; first--) {
		for (unsigned i = 1; i <= PROGRAMS; i++) {
			unsigned n = (turn[slot][first] + i) % PROGRAMS;
			struct mali_space *s = programs[n];

			if (s != NULL && s->first == first && ready(s, slot) && space_for(s)) {
				turn[slot][first] = n;
				return s;
			}
		}
	}
	return NULL;
}

static void
start(unsigned slot, unsigned space, uint64_t chain, uint32_t config, uint32_t flush_id)
{
	out64(SLOT(slot, JS_HEAD_NEXT), chain);
	out64(SLOT(slot, JS_AFFINITY_NEXT), chip.shader_present);
	out(SLOT(slot, JS_CONFIG_NEXT), space | config);
	out(SLOT(slot, JS_FLUSH_ID_NEXT), flush_id);
	hakios_barrier();                       /* the program's memory and the tables come first */
	out(SLOT(slot, JS_COMMAND_NEXT), JS_START);
}

/*
 * THE WINDOW SERVER'S PIXELS GO BEFORE WHAT IS THERE. An icon's glass, a widget, a page of a browser take the GPU 10 to 90 ms
 * in one piece, and a picture of the screen has 8: drawn after them it was late every time. So what another program has
 * waiting in the slot is taken out, and what it runs is told to stop at the next tile (well under a millisecond).
 */
static void
make_way(unsigned slot)
{
	struct slot *sl = &slots[slot];
	bool comes = sl->next.space != NULL && sl->next.space->first;

	if (pause_wanted == 0 || slot != FRAGMENT || !on || stuck || sl->stopping || sl->runs.space == NULL ||
	    (sl->runs.space->first && (sl->next.space == NULL || comes))) {
		return;
	}
	for (unsigned n = 0; n < PROGRAMS && !comes; n++) {
		comes = programs[n] != NULL && programs[n]->first && ready(programs[n], slot);
	}
	if (!comes) {
		return;
	}
	if (sl->next.space != NULL && !sl->next.space->first) {
		out(SLOT(slot, JS_COMMAND_NEXT), JS_NOP);
		if (in64(SLOT(slot, JS_HEAD_NEXT)) == 0) {
			return;                 /* (it has begun, the one before is over: the interrupt comes, and asks again) */
		}
		slot_take_back(slot);
	}
	if (!sl->runs.space->first && !sl->pausing) {
		sl->pausing = true;
		out(SLOT(slot, JS_COMMAND), JS_PAUSE(sl->runs.flag));
	}
}

/* Both slots are given all they can take. */
static void
fill(void)
{
	for (unsigned slot = 0; slot < SLOTS; slot++) {
		struct slot *sl = &slots[slot];

		make_way(slot);
		while (on && !stuck && !sl->stopping && sl->next.space == NULL) {
			struct mali_space *s;
			struct job job;

			/* (the one given before is still being taken: a moment) */
			if (sl->runs.space != NULL && !until(gpu + SLOT(slot, JS_COMMAND_NEXT), ~0u, JS_NOP, 5)) {
				break;
			}
			if ((s = whose_turn(slot)) == NULL || stuck) {
				break;
			}
			job = (struct job){ s, s->at[slot]++, sl->flag ^= 1 };
			spaces[s->here].jobs++;
			spaces[s->here].used = now_us();
			start(slot, (unsigned)s->here, pass_of(s, job.pass)->chain[slot],
			    JS_START_FLUSH | JS_FLUSH_REDUCTION | JS_END_CLEAN | JS_PRIORITY | (job.flag ? JS_CHAIN_FLAG : 0),
			    pass_of(s, job.pass)->flush_id);
			if (sl->runs.space == NULL) {
				sl->runs = job;
				sl->since = now_us();
			} else {
				sl->next = job;
			}
		}
	}
}

static void
job_interrupt(__unused void *context, __unused uint32_t intid)
{
	boolean_t was = hold();
	uint32_t raw, seen = 0, failed = 0, state = 0;

	/*
	 * A slot that goes from one chain to the next between the look and the clear shows one bit for two ends, so this is
	 * repeated until nothing is left, and at the end a slot that says it is idle is believed (Linux and Arm do the same).
	 */
	while (on && (raw = in(JOB_INT_RAWSTAT)) != 0) {
		for (unsigned slot = 0; slot < SLOTS; slot++) {
			uint32_t mine = 0x10001u << slot;

			if (raw & 1u << slot) {
				slot_step(slot, 0);
			}
			if (raw & 0x10000u << slot) {
				uint32_t status = in(SLOT(slot, JS_STATUS));
				struct job *runs = &slots[slot].runs;
				bool paused = (status & 0xff) == STATUS_PAUSED && slots[slot].pausing && runs->space != NULL;

				/* (the next is not begun until the failure has been cleared: taken back, and given again below) */
				out(SLOT(slot, JS_COMMAND_NEXT), JS_NOP);
				if (paused) {
					slot_take_back(slot);
					slot_paused(slot, in64(SLOT(slot, JS_TAIL)));
					seen |= 1u << slot;
					failed |= 1u << slot;
					continue;
				}
				if (runs->space != NULL && !slots[slot].stopping) {
					note("a chain of jobs failed", runs->space, slot, runs->pass, status, in64(SLOT(slot, JS_TAIL)));
				}
				slot_take_back(slot);
				slot_step(slot, status != 0 ? status : STATUS_TERMINATED);
				failed |= 1u << slot;
				if ((status & 0xff) == STATUS_BUS_FAULT) {
					stuck = true;           /* TTRX_3076 */
					kick();
				}
			}
			if (raw & mine) {
				seen |= 1u << slot;
			}
		}
		out(JOB_INT_CLEAR, raw);
		state = in(JOB_INT_STATE);
	}
	for (unsigned slot = 0; slot < SLOTS; slot++) {
		if ((seen & ~failed & 1u << slot) && slots[slot].runs.space != NULL && !(state & 0x10001u << slot)) {
			slot_step(slot, 0);
		}
	}
	fill();
	let_go(was);
}

/* A program's job reached for memory it has not got: its address space is taken away, and the job fails of that. */
static void
mmu_interrupt(__unused void *context, __unused uint32_t intid)
{
	boolean_t was = hold();
	uint32_t raw;

	while (on && (raw = in(MMU_INT_RAWSTAT)) != 0) {
		for (unsigned n = 0; n < SPACES; n++) {
			if (raw & 0x10001u << n) {
				note("a page fault", spaces[n].owner, n, 0, in(AS(n, AS_FAULTSTATUS)), in64(AS(n, AS_FAULTADDRESS)));
				spaces[n].dead = true;
				space_unset(n);
			}
		}
		out(MMU_INT_CLEAR, raw);
	}
	let_go(was);
}

/* ---- power (the thread's, with `on` false) ------------------------------------------------------------------ */

#if defined(HAKIOS_MMIO_TEST)
extern void hakios_test_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3);
#define smc hakios_test_smc
#else
static void
smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
            "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
}
#endif

static bool domain_on(void) { return (rd(pmu + PMU_G3D_STATUS) & 1) != 0; }

static bool
domain_off(void)
{
	reachable = false;
	wr(pmu + PMU_G3D_CONFIGURATION, rd(pmu + PMU_G3D_CONFIGURATION) & ~1u);
	if (!until(pmu + PMU_G3D_STATUS, 1, 0, 20000)) {
		return false;
	}
	wr(cmu_g3d + G3D_MUX_USER, rd(cmu_g3d + G3D_MUX_USER) & ~(1u << 4));
	wr(cmu_top + PLL_G3D_CON0, rd(cmu_top + PLL_G3D_CON0) & ~(1u << 4));
	wr(cmu_top + PLL_G3D_CON1, 0x10000001);
	return true;
}

static bool
domain_cycle(void)
{
	if (domain_on() && !domain_off()) {
		return false;
	}
	wr(cmu_top + PLL_G3D_CON1, 0x30000003);
	wr(cmu_top + PLL_G3D_CON0, rd(cmu_top + PLL_G3D_CON0) | 1u << 4);
	wr(cmu_g3d + G3D_MUX_USER, rd(cmu_g3d + G3D_MUX_USER) | 1u << 4);
	wr(pmu + PMU_G3D_OUT_SET, 2);
	delay(280);
	wr(pmu + PMU_G3D_CONFIGURATION, rd(pmu + PMU_G3D_CONFIGURATION) | 1u);
	if (!until(pmu + PMU_G3D_STATUS, 1, 1, 20000)) {
		return false;
	}
	smc(SMC_POWER_DOMAIN, 1, SMC_POWER_DOMAIN_G3D, 2);
	hakios_exynos_rests(PMU_G3D_CONFIGURATION);
	reachable = true;
	return true;
}

static bool
reset(void)
{
	out(GPU_INT_CLEAR, GPU_IRQ_RESET);
	out(GPU_COMMAND, GPU_SOFT_RESET);
	if (!until(gpu + GPU_INT_RAWSTAT, GPU_IRQ_RESET, GPU_IRQ_RESET, 100000)) {
		out(GPU_COMMAND, GPU_HARD_RESET);
		if (!until(gpu + GPU_INT_RAWSTAT, GPU_IRQ_RESET, GPU_IRQ_RESET, 100000)) {
			return false;
		}
	}
	out(GPU_INT_MASK, 0);
	out(JOB_INT_MASK, 0);
	out(MMU_INT_MASK, 0);
	out(GPU_INT_CLEAR, ~0u);
	out(JOB_INT_CLEAR, ~0u);
	out(MMU_INT_CLEAR, ~0u);
	return true;
}

static bool
cores(uint32_t what, uint32_t mask, bool power)
{
	out(power ? POWER_ON(what) : POWER_OFF(what), mask);
	return until(gpu + READY(what), mask, power ? mask : 0, 20000) && until(gpu + POWER_MOVING(what), mask, 0, 20000);
}

static void
read_chip(void)
{
	chip = (struct hakios_mali_info){
		.gpu_id = in(GPU_ID), .shader_present = in(PRESENT(SHADERS)), .tiler_present = in(PRESENT(TILER)),
		.l2_present = in(PRESENT(L2)), .l2_features = in(GPU_L2_FEATURES), .core_features = in(GPU_CORE_FEATURES),
		.tiler_features = in(GPU_TILER_FEATURES), .mem_features = in(GPU_MEM_FEATURES),
		.mmu_features = in(GPU_MMU_FEATURES), .max_threads = in(GPU_MAX_THREADS), .max_workgroup = in(GPU_MAX_WORKGROUP),
		.max_barrier = in(GPU_MAX_BARRIER), .thread_features = in(GPU_THREAD_FEATURES), .tls_alloc = in(GPU_TLS_ALLOC),
		.afbc_features = in(GPU_AFBC_FEATURES), .passes = PASSES,
	};
	for (unsigned i = 0; i < 4; i++) {
		chip.texture_features[i] = in(GPU_TEXTURE_FEATURES(i));
	}
	space_mask = in(GPU_AS_PRESENT) & ((1u << SPACES) - 1);
}

/*
 * The kernel's own page of jobs. An empty picture of 1024 x 32: a fragment job, its framebuffer 0x80 on and that one's
 * render target 0x80 further, into which nothing is written (the fields are those of Mesa's v9.xml). And a job that
 * writes a value, for the first try.
 */
#define OWN_PICTURE             0x000u
#define OWN_WRITE               0x200u
#define OWN_VALUE               0x280u
#define VALUE                   0x1234567855aa33ccull

static vm_offset_t own_page;
static uint64_t own_address;

static void
own_jobs(void)
{
	uint32_t *job = (uint32_t *)(own_page + OWN_PICTURE), *frame = job + 0x80 / 4, *target = frame + 0x80 / 4;
	uint32_t *store = (uint32_t *)(own_page + OWN_WRITE);

	bzero((void *)own_page, PAGE_SIZE);
	job[4] = 9u << 1 | 1u << 16;                    /* fragment; the first of its chain */
	job[9] = 63 | 1u << 16;                         /* up to tile 63, 1 */
	*(uint64_t *)&job[10] = (own_address + 0x80) | 1;
	frame[8] = frame[10] = 1023 | 31u << 16;        /* its size, and the last pixel drawn */
	frame[11] = 8u << 9 | 1u << 14 | 1u << 15 | 16u << 24;  /* tiles of 256 pixels, 16 KB of tile memory */
	target[0] = 1u << 26;                           /* R8G8B8A8 */
	target[1] = 19u << 3 | 0x688u << 16;            /* the same in memory, its channels in order; written: no */

	store[4] = 2u << 1 | 1u << 16;                  /* write a value */
	*(uint64_t *)&store[8] = own_address + OWN_VALUE;
	store[10] = 7;                                  /* 64 bits, the one that follows */
	*(uint64_t *)&store[12] = VALUE;
	hakios_cache_flush(own_page, own_page + PAGE_SIZE);
}

/*
 * TTRX_3485, as Arm's driver has it: the cores on, a job without effect on all of them, off again. Left out, or not
 * run to its end, whole tiles of 16 x 16 pixels of what is drawn afterwards keep what was there before. The job is
 * written anew each time: one that has run says so in its first words, and the chip refuses it then (0x58) -- the
 * kernel's first pass runs it as any other, and every power-up after that one went without.
 */
static bool
settle_cores(void)
{
	bool good = cores(SHADERS, chip.shader_present, true);

	if (good) {
		own_jobs();
		start(FRAGMENT, 0, own_address + OWN_PICTURE, JS_NO_DESCRIPTOR_BACK, 0);
		good = until(gpu + JOB_INT_RAWSTAT, 1u << FRAGMENT, 1u << FRAGMENT, 1000);
		out(JOB_INT_CLEAR, ~0u);
	}
	return cores(SHADERS, chip.shader_present, false) && good;
}

/* The GPU after a reset, ready for jobs. */
static bool
set_up(void)
{
	static unsigned said;

	out(GPU_SHADER_CONFIG, in(GPU_SHADER_CONFIG) | SC_VAR_ALGORITHM);
	out(GPU_JM_CONFIG, JM_IDVS_GROUP_SIZE);
	if (sysreg != 0) {
		wr(sysreg + SYSREG_COHERENCY, 3);
		out(GPU_COHERENCY_ENABLE, coherent_wanted != 0 && (in(GPU_COHERENCY_FEATURES) & 1) ? COHERENCY_ACE_LITE : COHERENCY_NONE);
	}
	if (!cores(L2, chip.l2_present, true)) {
		return false;
	}
	space_set(0, own);
	if (!settle_cores() && said++ < 20) {
		hakios_say("mali: the job that settles the shader cores did not end well (slot status %#x)\n", in(SLOT(FRAGMENT, JS_STATUS)));
	}
	return cores(SHADERS, chip.shader_present, true) && cores(TILER, chip.tiler_present, true);
}

static void
open_to_jobs(void)
{
	boolean_t was = hold();

	out(JOB_INT_CLEAR, ~0u);
	out(JOB_INT_MASK, 0x10001u * ((1u << SLOTS) - 1));
	out(MMU_INT_MASK, space_mask | space_mask << 16);
	on = true;
	stuck = false;
	quiet_since = now_us();
	fill();
	let_go(was);
}

/* Nobody touches the chip after this but the thread, and it has forgotten every program. */
static void
close_to_jobs(void)
{
	on = false;
	if (reachable) {
		out(JOB_INT_MASK, 0);
		out(MMU_INT_MASK, 0);
	}
	for (unsigned n = 0; n < SPACES; n++) {
		if (spaces[n].owner != NULL) {
			spaces[n].owner->here = -1;
		}
		spaces[n] = (struct chip_space){ 0 };
	}
}

static bool
power_on(void)
{
	if (!domain_cycle() || !reset() || !set_up()) {
		return false;
	}
	open_to_jobs();
	return true;
}

/* False: a pass came at the last moment. */
static bool
power_off(void)
{
	boolean_t was = hold();
	bool still = on && idle();

	if (still) {
		close_to_jobs();
	}
	let_go(was);
	if (still) {
		out(GPU_INT_CLEAR, GPU_IRQ_CLEANED);
		out(GPU_COMMAND, GPU_CLEAN_CACHES);
		(void)until(gpu + GPU_INT_RAWSTAT, GPU_IRQ_CLEANED, GPU_IRQ_CLEANED, 20000);
		(void)cores(SHADERS, chip.shader_present, false);
		(void)cores(TILER, chip.tiler_present, false);
		(void)cores(L2, chip.l2_present, false);
		(void)domain_off();
	}
	return still;
}

/* ---- when it hangs (the thread's) --------------------------------------------------------------------------- */

/* Every pass there is, failed. */
static void
fail_all(void)
{
	for (unsigned i = 0; i < PROGRAMS; i++) {
		struct mali_space *s = programs[i];

		for (uint64_t n = s != NULL ? s->done + 1 : 1; s != NULL && n <= s->given; n++) {
			pass_of(s, n)->left = 0;
			pass_of(s, n)->fault = STATUS_TERMINATED;
		}
		if (s != NULL) {
			count_done(s);
		}
	}
}

/* A chain that takes too long is told to stop; one that does not heed that within a look of the thread's: a reset. */
static void
look_for_hangs(void)
{
	uint64_t now = now_us();

	for (unsigned slot = 0; slot < SLOTS; slot++) {
		struct slot *sl = &slots[slot];

		if (sl->runs.space == NULL || now - sl->since < job_ms * 1000ull || (in(JOB_INT_RAWSTAT) & 0x10001u << slot)) {
			continue;               /* (that one is over: its interrupt waits for this to end) */
		}
		if (sl->stopping) {
			stuck = true;
			continue;
		}
		note("a chain of jobs takes too long: stopped", sl->runs.space, slot, sl->runs.pass, in(SLOT(slot, JS_STATUS)),
		    in64(SLOT(slot, JS_TAIL)));
		out(SLOT(slot, JS_COMMAND_NEXT), JS_NOP);
		slot_take_back(slot);
		sl->stopping = true;
		out(SLOT(slot, JS_COMMAND), JS_HARD_STOP);
	}
}

static void
give_up(void)
{
	boolean_t was = hold();

	close_to_jobs();
	lost = true;
	fail_all();
	let_go(was);
	(void)domain_off();
	hakios_say("mali: NO GPU for the rest of this run\n");
}

static void
start_again(void)
{
	boolean_t was;
	bool good;

	/* (what else runs has a moment to end well) */
	for (unsigned i = 0; i < 50; i++) {
		bool busy = false;

		was = hold();
		for (unsigned slot = 0; slot < SLOTS; slot++) {
			busy |= slots[slot].runs.space != NULL && !slots[slot].stopping;
		}
		let_go(was);
		if (!busy) {
			break;
		}
		IOSleep(1);
	}
	was = hold();
	for (unsigned slot = 0; slot < SLOTS; slot++) {
		slot_take_back(slot);
		if (slots[slot].runs.space != NULL) {
			slot_step(slot, STATUS_TERMINATED);
		}
	}
	close_to_jobs();
	let_go(was);
	good = (reset() && set_up()) || (domain_cycle() && reset() && set_up());
	hakios_say("mali: reset: %s\n", good ? "it works again" : "it does not come back");
	if (good) {
		open_to_jobs();
	} else {
		give_up();
	}
}

/* ---- the thread --------------------------------------------------------------------------------------------- */

#define LOOK_MS                 100     /* between two looks at jobs that run */

static void
say_notes(void)
{
	for (;;) {
		boolean_t was = hold();
		bool more = notes_said != notes_made;
		struct note n = notes[notes_said % 8];

		notes_said += more;
		let_go(was);
		if (!more) {
			return;
		}
		hakios_say("mali: %s: %s (%d), %s %u, pass %llu: status %#x at %#llx\n", n.what, n.name, n.pid,
		    n.pass != 0 ? "slot" : "address space", n.slot, (unsigned long long)n.pass, n.status,
		    (unsigned long long)n.address);
	}
}

/* Until something is to be done, or for `ms` at most (0: however long that is). */
static void
sleep_until_kicked(uint32_t ms)
{
	boolean_t was;
	bool already;

	if (ms != 0) {
		assert_wait_timeout((event_t)&work, THREAD_UNINT, ms, NSEC_PER_MSEC);
	} else {
		assert_wait((event_t)&work, THREAD_UNINT);
	}
	was = hold();
	already = kicked;
	let_go(was);
	if (already) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/*
 * Passes wait and no slot has anything to do: they are looked at once more, should a look have been missed; and when that
 * starts nothing for STILL_MS, what each program waits for is said, once a standstill. (gpu_lock; true: to be said)
 */
#define STILL_MS                1000
static uint64_t still_since;                    /* since when nothing was begun though something waits, us; 0: it moves */
static bool still_said;
static unsigned looked_again;                   /* how often the second look began something */

static bool
look_for_standstill(void)
{
	bool say = false;

	if (slots[FRAGMENT].runs.space != NULL || slots[VERTEX].runs.space != NULL) {
		still_since = 0;
		still_said = false;
		return false;
	}
	fill();
	if (slots[FRAGMENT].runs.space != NULL || slots[VERTEX].runs.space != NULL) {
		looked_again += still_since != 0;       /* (the first look may be the first there was) */
		still_since = 0;
		still_said = false;
	} else if (still_since == 0) {
		still_since = now_us();
	} else if (!still_said && now_us() - still_since >= STILL_MS * 1000ull) {
		say = still_said = true;
	}
	return say;
}

static void
say_standstill(void)
{
	hakios_say("mali: A STANDSTILL: passes wait and nothing runs (looks that helped so far: %u)\n", looked_again);
	for (unsigned i = 0; i < PROGRAMS; i++) {
		boolean_t was = hold();
		struct mali_space *s = programs[i];
		struct pass p = { 0 };
		char name[20] = "", others[2][20] = { "", "" };
		uint64_t given = 0, done = 0, at[SLOTS] = { 0 }, other_done[2] = { 0 };
		uint32_t panel = 0;
		int here = -1, pid = 0;
		bool waits = s != NULL && s->done != s->given;

		if (waits) {
			p = *pass_of(s, s->done + 1);
			strlcpy(name, s->name, sizeof(name));
			given = s->given;
			done = s->done;
			at[0] = s->at[0];
			at[1] = s->at[1];
			here = s->here;
			pid = s->pid;
			panel = p.shown_over != NULL ? *p.shown_over : 0;
			for (unsigned k = 0; k < MIN(2, HAKIOS_MALI_OTHERS); k++) {
				if (p.others[k].space != NULL) {
					strlcpy(others[k], p.others[k].space->name, sizeof(others[k]));
					other_done[k] = p.others[k].space->done;
				}
			}
		}
		let_go(was);
		if (waits) {
			hakios_say("mali: standstill: %s (%d), space %d: given %llu, done %llu, next pixels %llu vertices %llu; the first: left %#x, after %llu %llu, "
			    "panel %u of %u, %s %llu of %llu, %s %llu of %llu\n", name, pid, here, (unsigned long long)given, (unsigned long long)done,
			    (unsigned long long)at[0], (unsigned long long)at[1], p.left, (unsigned long long)p.after[0], (unsigned long long)p.after[1],
			    panel, p.shown_over != NULL ? p.shows : 0, others[0], (unsigned long long)other_done[0], (unsigned long long)p.others[0].pass,
			    others[1], (unsigned long long)other_done[1], (unsigned long long)p.others[1].pass);
		}
	}
}

static void
mali_loop(void)
{
	for (;;) {
		bool busy, turn_on, turn_off, trouble, still = false;
		boolean_t was = hold();

		kicked = false;
		busy = !idle();
		if (on && busy && !stuck) {
			look_for_hangs();
			still = look_for_standstill();
		}
		trouble = on && stuck;
		turn_on = !on && !lost && busy;
		turn_off = on && !busy && idle_ms != 0 && now_us() - quiet_since >= idle_ms * 1000ull;
		resting = !busy;
		let_go(was);
		say_notes();
		if (still) {
			say_standstill();
		}
		if (trouble) {
			start_again();
		} else if (turn_on) {
			if (!power_on() && !power_on()) {
				give_up();
			}
		} else if (turn_off) {
			(void)power_off();
		} else {
			sleep_until_kicked(on && busy ? LOOK_MS : on && idle_ms != 0 ? idle_ms : 0);
		}
	}
}

/*
 * gpu_log=1: every second in which the GPU ran, how long each slot was at work and the chains that took the longest: whose,
 * the picture's size, its draws, L: what was there read first. gpu_log=MS (2 or more): each chain that took that long, too;
 * gpu_log=US (100 or more): that long in microseconds.
 */
static void
log_loop(void)
{
	static struct ran most[10];
	unsigned said = 0;

	for (;;) {
		static char line[900];
		uint64_t busy[SLOTS] = { 0 };
		unsigned count[SLOTS] = { 0 }, kept = 0, made;
		size_t at = 0;

		assert_wait_timeout((event_t)&ran_made, THREAD_UNINT, gpu_log < 100 ? 1000 : 150, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
		made = ran_made;
		if (made - said > sizeof(ran) / sizeof(ran[0])) {
			said = made - sizeof(ran) / sizeof(ran[0]);
		}
		for (; said != made; said++) {
			struct ran r = ran[said % (sizeof(ran) / sizeof(ran[0]))];
			unsigned i;

			busy[r.slot] += r.us;
			count[r.slot]++;
			if (gpu_log > 1 && r.us >= (gpu_log < 100 ? gpu_log * 1000 : gpu_log)) {
				hakios_tl("tl: j %s%u %u at %llu %s %ux%u %u%s held %u\n", r.slot == FRAGMENT ? "p" : "v", r.pass, r.us, (unsigned long long)r.began,
				    r.name, (r.what & 0xff) * 16, (r.what >> 8 & 0xff) * 16, r.what >> 16 & 1023, r.what >> 26 & 1 ? " L" : "", r.held);
			}
			for (i = kept; i > 0 && most[i - 1].us < r.us; i--) {
				if (i < sizeof(most) / sizeof(most[0])) {
					most[i] = most[i - 1];
				}
			}
			if (i < sizeof(most) / sizeof(most[0])) {
				most[i] = r;
				kept += kept < sizeof(most) / sizeof(most[0]);
			}
		}
		if (count[FRAGMENT] + count[VERTEX] == 0) {
			continue;
		}
		for (unsigned i = 0; i < kept && at < sizeof(line) - 90; i++) {
			const struct ran *r = &most[i];

			at += (size_t)scnprintf(line + at, sizeof(line) - at, "; %s %s%u %ux%u %ud%s%s %u.%u at %u.%u", r->name,
			    r->slot == FRAGMENT ? "" : "v", r->pass, (r->what & 0xff) * 16, (r->what >> 8 & 0xff) * 16,
			    r->what >> 16 & 1023, r->what >> 26 & 1 ? "L" : "", r->what >> 28 > 1 ? "m" : "", r->us / 1000, r->us / 100 % 10,
			    (unsigned)(r->began / 1000 % 100000), (unsigned)(r->began / 100 % 10));
		}
		hakios_say("gpu: %u pixels %llu ms, %u paused so far, %u vertices %llu ms%s\n", count[FRAGMENT],
		    (unsigned long long)(busy[FRAGMENT] / 1000), pauses, count[VERTEX], (unsigned long long)(busy[VERTEX] / 1000), line);
	}
}

static void
log_thread(__unused void *arg, __unused wait_result_t wr)
{
	log_loop();
}

/*
 * A new frame is given while the picture it is drawn into is still on the panel, for the rest of a refresh: its pixels
 * wait in the queue, and this looks at the panel. (The program that gave it goes on. It used to wait for the panel with
 * the processor running, 3 to 8 ms of every frame, and what was not over by then was drawn into the picture on show.)
 */
static void
panel_loop(void)
{
	for (;;) {
		boolean_t was = hold();
		bool look = held != 0;

		held = 0;
		if (look && on) {
			fill();                 /* (sets it again, if one still waits) */
		}
		look = held != 0;
		if (!look) {
			assert_wait((event_t)&held, THREAD_UNINT);
		}
		let_go(was);
		if (look) {
			delay_for_interval(HELD_LOOK_US, NSEC_PER_USEC);
			hakios_display_poll_settle();
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

static void panel_thread(__unused void *argument, __unused wait_result_t result) { panel_loop(); }

/* The first pass is the kernel's own: a value written on slot 1, an empty picture on slot 0, both by their interrupts. */
static bool
first_try(void)
{
	struct hakios_mali_pass pass = { .chain = { own_address + OWN_PICTURE, own_address + OWN_WRITE } };
	volatile uint64_t *value = (volatile uint64_t *)(own_page + OWN_VALUE);
	uint64_t began = now_us(), n = hakios_mali_submit(own, &pass, NULL, 0, NULL, 0, 0);
	int result = hakios_mali_wait(own, n, 1000000);

	hakios_cache_flush(own_page, own_page + PAGE_SIZE);
	hakios_say("mali: first pass: %s after %llu us, wrote %#llx: %s\n", result == HAKIOS_MALI_DONE ? "done" :
	    result == HAKIOS_MALI_LATE ? "NOT DONE" : "FAILED", (unsigned long long)(now_us() - began), (unsigned long long)*value, *value == VALUE ? "right" : "WRONG");
	if (result == HAKIOS_MALI_LATE) {
		hakios_say("mali: jobs: raw %#x mask %#x state %#x, slots %#x %#x, page faults %#x\n", in(JOB_INT_RAWSTAT), in(JOB_INT_MASK),
		    in(JOB_INT_STATE), in(SLOT(0, JS_STATUS)), in(SLOT(1, JS_STATUS)), in(MMU_INT_RAWSTAT));
	}
	return result == HAKIOS_MALI_DONE && *value == VALUE;
}

bool hakios_mali_coherent(void) { return coherent; }

/*
 * Does the GPU see what is only in a processor's cache, and does a processor see what the GPU wrote over a line it has
 * cached? Tried, not believed: Samsung's code sets the bus up for it and their device tree does not say whether it is
 * so on a Note20 Ultra. Jobs that write a value each stand in a page mapped as shared, written and never cleaned out of the
 * cache; so do the values, between words the processor has written and which must stay.
 */
#define TRY_JOBS                64u
#define TRY_JOB                 0x80u           /* bytes from one to the next */
#define TRY_VALUES              0x2000u
#define TRY_VALUE(i)            (VALUE ^ (uint64_t)(i) << 40 ^ (uint64_t)(i) * 0x01010101u)

static bool
try_shared(void)
{
	const uint32_t features = in(GPU_COHERENCY_FEATURES);
	unsigned right = 0, kept = 0;
	uint64_t address = 0, began, n = 0;
	int result = HAKIOS_MALI_FAILED;
	vm_offset_t page = 0;

	if (coherent_wanted == 0 || !(features & 1)) {
		hakios_say("mali: the processors' caches: %s (%#x)\n", coherent_wanted == 0 ? "left alone" : "the GPU cannot see them", features);
		coherent_wanted = 0;                    /* (it is set up as one that cannot already: set_up()) */
		return false;
	}
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    (address = hakios_mali_address(own, PAGE_SIZE, 0)) == 0 ||
	    !hakios_mali_map(own, address, kvtophys(page), PAGE_SIZE, HAKIOS_MALI_SHARED)) {
		return false;
	}
	hakios_mali_mapped(own, address, PAGE_SIZE);
	hakios_cache_flush(page, page + PAGE_SIZE);     /* (zeros in memory: no job, if that is what the GPU finds) */
	for (unsigned i = 0; i < TRY_JOBS; i++) {
		uint32_t *job = (uint32_t *)(page + i * TRY_JOB);
		volatile uint64_t *line = (volatile uint64_t *)(page + TRY_VALUES + i * 64);

		job[4] = 2u << 1 | (i + 1) << 16;       /* write a value; the chain's job i + 1 */
		*(uint64_t *)&job[6] = i + 1 < TRY_JOBS ? address + (i + 1) * TRY_JOB : 0;
		*(uint64_t *)&job[8] = address + TRY_VALUES + i * 64 + 24;
		job[10] = 7;
		*(uint64_t *)&job[12] = TRY_VALUE(i);
		for (unsigned w = 0; w < 8; w++) {
			line[w] = ~TRY_VALUE(i) + w;
		}
	}
	began = now_us();
	{
		struct hakios_mali_pass pass = { .chain = { 0, address } };

		n = hakios_mali_submit(own, &pass, NULL, 0, NULL, 0, 0);
		result = hakios_mali_wait(own, n, 300000);
	}
	for (unsigned i = 0; i < TRY_JOBS; i++) {
		volatile uint64_t *line = (volatile uint64_t *)(page + TRY_VALUES + i * 64);
		bool same = true;

		right += line[3] == TRY_VALUE(i);
		for (unsigned w = 0; w < 8; w++) {
			same = same && (w == 3 || line[w] == ~TRY_VALUE(i) + w);
		}
		kept += same;
	}
	hakios_say("mali: the processors' caches: features %#x, %s after %llu us, %u of %u values right, %u lines kept: %s\n", features,
	    result == HAKIOS_MALI_DONE ? "done" : result == HAKIOS_MALI_LATE ? "NOT DONE" : "failed", (unsigned long long)(now_us() - began),
	    right, TRY_JOBS, kept, result == HAKIOS_MALI_DONE && right == TRY_JOBS && kept == TRY_JOBS ? "the GPU sees them" : "NOT seen by the GPU");
	if (result == HAKIOS_MALI_LATE) {
		return false;                   /* (the page stays: something may write to it yet) */
	}
	hakios_mali_unmap(own, address, PAGE_SIZE);
	hakios_mali_address_free(own, address, PAGE_SIZE);
	kmem_free(kernel_map, page, PAGE_SIZE);
	return result == HAKIOS_MALI_DONE && right == TRY_JOBS && kept == TRY_JOBS;
}

/* Tried without success: the GPU from its reset on, as one that cannot. */
static bool
go_without(void)
{
	boolean_t was = hold();

	close_to_jobs();
	fail_all();
	let_go(was);
	coherent_wanted = 0;
	return power_on();
}

static bool
bring_up(void)
{
	static volatile struct hakios_mali_shown shown;

	pmu = ml_io_map(PMU, PMU_SIZE);
	cmu_top = ml_io_map(CMU_TOP, 0x1000);
	cmu_g3d = ml_io_map(CMU_G3D, 0x1000);
	sysreg = ml_io_map(SYSREG_G3D, 0x1000);
	gpu = ml_io_map(GPU, GPU_SIZE);
	if (pmu == 0 || cmu_top == 0 || cmu_g3d == 0 || gpu == 0 || !domain_cycle() || !reset()) {
		hakios_say("mali: no power, or no answer to a reset\n");
		return false;
	}
	read_chip();
	{
		uint32_t pll = rd(cmu_top + PLL_G3D_CON3), p = pll >> 8 & 0x3f;

		hakios_say("mali: Mali %#x r%up%u, %u shader cores (%#x), %u address spaces, %u MHz\n", chip.gpu_id >> 16,
		    chip.gpu_id >> 12 & 0xf, chip.gpu_id >> 4 & 0xff, (unsigned)__builtin_popcount(chip.shader_present),
		    chip.shader_present, (unsigned)__builtin_popcount(space_mask), p != 0 ? 26 * (pll >> 16 & 0x3ff) / (p << (pll & 7)) : 0);
	}
	own = hakios_mali_space_new(0, "kernel", true, &shown);
	if (own == NULL || space_mask == 0 || chip.shader_present == 0 ||
	    kmem_alloc(kernel_map, &own_page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    (own_address = hakios_mali_address(own, PAGE_SIZE, 0)) == 0 ||
	    !hakios_mali_map(own, own_address, kvtophys(own_page), PAGE_SIZE, 0)) {
		return false;
	}
	hakios_mali_mapped(own, own_address, PAGE_SIZE);
	if (gic_v3_spi_attach(INTID_JOB, false, job_interrupt, NULL) != KERN_SUCCESS ||
	    gic_v3_spi_attach(INTID_MMU, false, mmu_interrupt, NULL) != KERN_SUCCESS) {
		hakios_say("mali: its interrupts are not to be had\n");
		return false;
	}
	if (!set_up()) {
		hakios_say("mali: its cores do not come on: L2 %#x, shaders %#x, tiler %#x\n", in(READY(L2)), in(READY(SHADERS)),
		    in(READY(TILER)));
		return false;
	}
	open_to_jobs();
	if (!first_try()) {
		return false;
	}
	coherent = try_shared();
	return coherent || coherent_wanted == 0 || go_without();
}

static void
mali_thread(__unused void *parameter, __unused wait_result_t result)
{
	if (bring_up()) {
		HakiosMaliStart();
		mali_loop();
	}
	say_notes();
	if (pmu != 0 && cmu_top != 0 && cmu_g3d != 0) {
		give_up();
	}
	thread_terminate(current_thread());
}

void
hakios_mali_init(void)
{
	uint32_t wanted = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("mali", &wanted, sizeof(wanted)) || wanted == 0) {
		return;
	}
	PE_parse_boot_argn("mali_idle_ms", &idle_ms, sizeof(idle_ms));
	PE_parse_boot_argn("mali_job_ms", &job_ms, sizeof(job_ms));
	PE_parse_boot_argn("mali_coherent", &coherent_wanted, sizeof(coherent_wanted));
	PE_parse_boot_argn("mali_pause", &pause_wanted, sizeof(pause_wanted));
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	if (gpu_log != 0 && kernel_thread_start(log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios mali log");
		thread_deallocate(thread);
	}
	if (kernel_thread_start(mali_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios mali");
		thread_deallocate(thread);
	}
	if (kernel_thread_start(panel_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios panel");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c): one processor, interrupts off, no locks. Its tables are in memory about to be reused. */
void
hakios_mali_quiesce(void)
{
	if (pmu == 0 || cmu_top == 0 || cmu_g3d == 0) {
		return;
	}
	if (gpu != 0 && reachable) {
		out(JOB_INT_MASK, 0);
		out(MMU_INT_MASK, 0);
		out(GPU_INT_CLEAR, GPU_IRQ_RESET);
		out(GPU_COMMAND, GPU_SOFT_RESET);       /* (what it writes ends well first) */
		(void)until(gpu + GPU_INT_RAWSTAT, GPU_IRQ_RESET, GPU_IRQ_RESET, 10000);
	}
	if (domain_on()) {
		(void)domain_off();
	}
}

/* ---- for the service: programs ------------------------------------------------------------------------------ */

bool
hakios_mali_info(struct hakios_mali_info *info)
{
	*info = chip;
	return chip.gpu_id != 0 && !lost;
}

struct mali_space *
hakios_mali_space_new(int pid, const char *name, bool first, volatile struct hakios_mali_shown *shown)
{
	struct mali_space *s = kalloc_type(struct mali_space, Z_WAITOK | Z_ZERO);
	boolean_t was;
	unsigned n;

	if (s == NULL) {
		return NULL;
	}
	s->at[FRAGMENT] = s->at[VERTEX] = 1;
	s->here = -1;
	s->shown = shown;
	s->first = first;
	s->pid = pid;
	strlcpy(s->name, name, sizeof(s->name));
	s->holes = kalloc_type(struct hole, Z_WAITOK | Z_ZERO);
	if (s->holes != NULL) {
		s->holes->start = ADDRESSES_START;
		s->holes->size = ADDRESSES_END - ADDRESSES_START;
	}
	if (s->holes == NULL || kmem_alloc(kernel_map, &s->tables, TABLES_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		if (s->holes != NULL) {
			kfree_type(struct hole, s->holes);
		}
		kfree_type(struct mali_space, s);
		return NULL;
	}
	*(uint64_t *)s->tables = kvtophys((vm_offset_t)LEVEL1(s)) | PTE_TABLE;
	for (unsigned i = 0; i < 4; i++) {
		LEVEL1(s)[i] = kvtophys((vm_offset_t)LEVEL2(s) + i * 4096) | PTE_TABLE;
	}
	hakios_cache_clean(s->tables, s->tables + TABLES_SIZE);

	was = hold();
	for (n = 0; n < PROGRAMS && programs[n] != NULL; n++) {
	}
	if (n < PROGRAMS) {
		programs[n] = s;
	}
	let_go(was);
	if (n == PROGRAMS) {
		hakios_mali_space_free(s);
		return NULL;
	}
	return s;
}

void
hakios_mali_space_end(struct mali_space *s)
{
	boolean_t was = hold();
	uint64_t last = s->given;

	s->ended = true;
	/* what is in no slot is not begun any more */
	for (uint64_t n = s->done + 1; n <= last; n++) {
		uint32_t in_slots = 0;

		for (unsigned slot = 0; slot < SLOTS; slot++) {
			in_slots |= (slots[slot].runs.space == s && slots[slot].runs.pass == n) << slot;
			in_slots |= (slots[slot].next.space == s && slots[slot].next.pass == n) << slot;
		}
		pass_of(s, n)->left &= in_slots;
	}
	count_done(s);
	if (on) {
		fill();                 /* (whoever waited for one that is not begun any more: no interrupt comes for it) */
	}
	let_go(was);
	while (hakios_mali_wait(s, last, 1000000) == HAKIOS_MALI_LATE) {
	}
}

void
hakios_mali_space_free(struct mali_space *s)
{
	boolean_t was;

	hakios_mali_space_end(s);
	was = hold();
	for (unsigned n = 0; n < PROGRAMS; n++) {
		if (programs[n] == s) {
			programs[n] = NULL;
		}
		/* (whoever waited for a pass of its: that is over) */
		for (uint64_t k = programs[n] != NULL ? programs[n]->done + 1 : 1; programs[n] != NULL && k <= programs[n]->given; k++) {
			for (unsigned i = 0; i < HAKIOS_MALI_OTHERS; i++) {
				if (pass_of(programs[n], k)->others[i].space == s) {
					pass_of(programs[n], k)->others[i].space = NULL;
				}
			}
		}
	}
	if (s->here >= 0) {
		space_take_away((unsigned)s->here);
	}
	if (on) {
		fill();
	}
	let_go(was);

	for (unsigned i = 0; i < 512; i++) {
		if (s->leaves[i] != NULL) {
			kmem_free(kernel_map, (vm_offset_t)s->leaves[i], PAGE_SIZE);
		}
	}
	kmem_free(kernel_map, s->tables, TABLES_SIZE);
	while (s->holes != NULL) {
		struct hole *h = s->holes;

		s->holes = h->next;
		kfree_type(struct hole, h);
	}
	kfree_type(struct mali_space, s);
}

/* ---- for the service: GPU memory ---------------------------------------------------------------------------- */

/* (a page after every buffer stays free: running off the end of one is a fault, not the next one's data) */
static uint64_t span(uint64_t size) { return round_page(size) + PAGE_SIZE; }

uint64_t
hakios_mali_address(struct mali_space *s, uint64_t size, uint32_t flags)
{
	uint64_t address = 0;

	if (size == 0 || size > ADDRESSES_END || ((flags & HAKIOS_MALI_CODE) && size > 1ull << CODE_LINE)) {
		return 0;
	}
	size = span(size);
	lck_mtx_lock(&memory_lock);
	for (struct hole **link = &s->holes, *h; (h = *link) != NULL && address == 0; link = &h->next) {
		uint64_t at = h->start, end = h->start + h->size;

		if ((flags & HAKIOS_MALI_CODE) && at >> CODE_LINE != (at + size - PAGE_SIZE - 1) >> CODE_LINE) {
			at = ((at >> CODE_LINE) + 1) << CODE_LINE;
		}
		if (at >= end || end - at < size) {
			continue;
		}
		if (at != h->start && at + size != end) {
			struct hole *after = kalloc_type(struct hole, Z_WAITOK | Z_ZERO);

			if (after == NULL) {
				break;
			}
			*after = (struct hole){ .next = h->next, .start = at + size, .size = end - at - size };
			h->next = after;
			h->size = at - h->start;
		} else if (at != h->start) {
			h->size -= size;
		} else {
			h->start += size;
			h->size -= size;
		}
		address = at;
		if (h->size == 0) {
			*link = h->next;
			kfree_type(struct hole, h);
			break;
		}
	}
	lck_mtx_unlock(&memory_lock);
	return address;
}

void
hakios_mali_address_free(struct mali_space *s, uint64_t address, uint64_t size)
{
	struct hole *made = kalloc_type(struct hole, Z_WAITOK | Z_ZERO), *before = NULL, *after;

	size = span(size);
	lck_mtx_lock(&memory_lock);
	for (after = s->holes; after != NULL && after->start < address; after = after->next) {
		before = after;
	}
	if (before != NULL && before->start + before->size == address) {
		before->size += size;
		if (after != NULL && address + size == after->start) {
			before->size += after->size;
			before->next = after->next;
			kfree_type(struct hole, after);
		}
	} else if (after != NULL && address + size == after->start) {
		after->start = address;
		after->size += size;
	} else if (made != NULL) {
		*made = (struct hole){ .next = after, .start = address, .size = size };
		*(before != NULL ? &before->next : &s->holes) = made;
		made = NULL;
	}
	lck_mtx_unlock(&memory_lock);
	if (made != NULL) {
		kfree_type(struct hole, made);
	}
}

/* The entries for a page of the GPU's addresses, with the tables above them; NULL: no memory for them. (memory_lock) */
static uint64_t *
entry_of(struct mali_space *s, uint64_t address, bool make)
{
	unsigned n = (unsigned)(address >> LEAF_SHIFT);

	if (s->leaves[n] == NULL) {
		vm_offset_t leaf;

		if (!make || kmem_alloc(kernel_map, &leaf, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		hakios_cache_clean(leaf, leaf + PAGE_SIZE);
		for (unsigned i = 0; i < 4; i++) {
			LEVEL2(s)[4 * n + i] = (kvtophys(leaf) + i * 4096) | PTE_TABLE;
		}
		hakios_cache_clean((uintptr_t)&LEVEL2(s)[4 * n], (uintptr_t)&LEVEL2(s)[4 * n + 4]);
		s->leaves[n] = (uint64_t *)leaf;
	}
	return &s->leaves[n][address >> 12 & 2047];
}

static bool
within(uint64_t address, uint64_t size)
{
	return ((address | size) & 4095) == 0 && address >= ADDRESSES_START && address < ADDRESSES_END && size <= ADDRESSES_END - address;
}

bool
hakios_mali_map(struct mali_space *s, uint64_t address, uint64_t physical, uint64_t size, uint32_t flags)
{
	uint64_t bits = ((flags & HAKIOS_MALI_SHARED) ? (PTE_PAGE & ~PTE_SHARED_MASK) | PTE_SHARED : PTE_PAGE) |
	    ((flags & (HAKIOS_MALI_READ_ONLY | HAKIOS_MALI_CODE)) ? PTE_READ_ONLY : 0) |
	    ((flags & HAKIOS_MALI_CODE) ? 0 : PTE_NO_CODE);
	bool good = within(address, size) && (physical & 4095) == 0;

	lck_mtx_lock(&memory_lock);
	for (uint64_t offset = 0; good && offset < size; offset += 4096) {
		uint64_t *entry = entry_of(s, address + offset, true);

		if ((good = entry != NULL)) {
			*entry = (physical + offset) | bits;
		}
	}
	lck_mtx_unlock(&memory_lock);
	return good;
}

/* The entries of [address, address + size) out of the processor's cache, and what the chip knew of them forgotten. */
void
hakios_mali_mapped(struct mali_space *s, uint64_t address, uint64_t size)
{
	boolean_t was;

	if (size == 0 || !within(address, size)) {
		return;
	}
	lck_mtx_lock(&memory_lock);
	for (uint64_t at = address; at < address + size;) {
		uint64_t end = MIN(((at >> LEAF_SHIFT) + 1) << LEAF_SHIFT, address + size);
		uint64_t *first = entry_of(s, at, false);

		if (first != NULL) {
			hakios_cache_clean((uintptr_t)first, (uintptr_t)(first + ((end - at) >> 12)));
		}
		at = end;
	}
	lck_mtx_unlock(&memory_lock);
	was = hold();
	if (on && s->here >= 0 && !spaces[s->here].dead) {
		space_flush((unsigned)s->here, address, address + size, AS_FLUSH_PT);
	}
	let_go(was);
}

void
hakios_mali_unmap(struct mali_space *s, uint64_t address, uint64_t size)
{
	if (!within(address, size)) {
		return;
	}
	lck_mtx_lock(&memory_lock);
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		uint64_t *entry = entry_of(s, address + offset, false);

		if (entry != NULL) {
			*entry = 0;
		}
	}
	lck_mtx_unlock(&memory_lock);
	hakios_mali_mapped(s, address, size);
}

/* ---- for the service: passes -------------------------------------------------------------------------------- */

uint64_t
hakios_mali_submit(struct mali_space *s, const struct hakios_mali_pass *pass, const struct hakios_mali_other *others, unsigned count,
    volatile const uint32_t *shown_over, uint32_t shows, uint32_t what)
{
	for (;;) {
		boolean_t was = hold();
		uint64_t n = s->given + 1, room = s->given - PASSES + 1;
		bool full = s->given - s->done == PASSES, refused = lost || s->ended;

		if (!full && !refused) {
			struct pass *p = pass_of(s, n);

			*p = (struct pass){ .flush_id = on ? in(GPU_LATEST_FLUSH_ID) : 0, .shown_over = shown_over, .shows = shows, .what = what };
			for (unsigned slot = 0; slot < SLOTS; slot++) {
				p->chain[slot] = pass->chain[slot];
				p->after[slot] = MIN(pass->after[slot], n - 1);
				p->left |= (uint32_t)(pass->chain[slot] != 0) << slot;
			}
			for (unsigned i = 0; i < MIN(count, HAKIOS_MALI_OTHERS); i++) {
				p->others[i] = others[i];
			}
			s->given = n;
			count_done(s);          /* (one of no chain at all) */
			if (on) {
				fill();
			}
			if (resting) {          /* (it switches the power on, and looks after what runs) */
				resting = false;
				kick();
			}
		}
		let_go(was);
		if (!full || refused) {
			return refused ? 0 : n;
		}
		if (hakios_mali_wait(s, room, 1000000) == HAKIOS_MALI_LATE) {
			was = hold();
			kick();                 /* (a second without one of 64 over: the thread looks what the matter is) */
			let_go(was);
		}
	}
}

int
hakios_mali_wait(struct mali_space *s, uint64_t n, uint64_t us)
{
	uint64_t began = now_us();

	for (;;) {
		uint64_t gone = now_us() - began, more = gone < us ? us - gone : 0;
		boolean_t was;
		bool done, failed;

		if (more != 0) {
			assert_wait_timeout((event_t)s, THREAD_UNINT, (uint32_t)MIN(more, 1000000), NSEC_PER_USEC);
		}
		was = hold();
		done = s->done >= n;
		failed = done && s->given - n < PASSES && n != 0 && pass_of(s, n)->fault != 0;
		let_go(was);
		if (done || more == 0) {
			if (more != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			return failed ? HAKIOS_MALI_FAILED : done ? HAKIOS_MALI_DONE : HAKIOS_MALI_LATE;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

uint64_t hakios_mali_done(struct mali_space *s) { return __atomic_load_n(&s->done, __ATOMIC_ACQUIRE); }
uint64_t hakios_mali_given(struct mali_space *s) { return __atomic_load_n(&s->given, __ATOMIC_ACQUIRE); }
