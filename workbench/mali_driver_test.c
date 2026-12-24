/*
 * The Mali-G77's driver (drivers/board/mali.c), run as it is against a model of the chip: its power domain, reset and
 * power requests that take a while, address spaces that walk the driver's own tables and remember what they found until
 * told to forget it, and two job slots with a job and a next one each. The model is what the driver was written for,
 * from Linux's and Arm's drivers, not a chip. It complains by itself about:
 *
 *   a register touched without power, a flush of an address space that is not locked, a translation used that is no longer
 *   the tables', a job begun before the shader cores were settled (TTRX_3485) or without power for them
 *
 *   mali_driver_test SCENARIO       one scenario a process: the driver keeps its state in statics
 */
#include <stdarg.h>
#include <unistd.h>

#define scnprintf               snprintf        /* (gpu_log's lines) */
#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#define KERNEL 1
#include "board/mali.c"

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { uint64_t give_up_at = now_us() + (ms) * 1000ull; \
	while (!(cond) && now_us() < give_up_at) { usleep(200); } } while (0)

/* ---- the model ---------------------------------------------------------------------------------------------- */

#define CORES                   0x670077u
#define NOT_YET                 3               /* looks at a register before what was asked for is so */

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t regs[GPU_SIZE / 4], pmu_regs[PMU_SIZE / 4], top_regs[0x400], g3d_regs[0x400];
static bool powered, settled, dead_chip, deaf;  /* dead_chip: no reset works; deaf: a stop is not heeded */
static unsigned resets, smcs, settles, domain_cycles, stops;
static uint32_t ready_now[3], moving[3];
/* the processors' caches: not seen; seen; said to be, but the GPU finds what is in memory (nothing); a read of them never ends */
static enum { BLIND, SEES, LIES, HANGS } sight;
static uint32_t bus_says;               /* the bus's own register for it */
static bool through_caches;             /* what walk() found last is mapped as shared */
static int moving_looks, reset_looks = -1, clean_looks = -1;

#define KNOWN                   512
static struct model_space {
	uint64_t table;
	uint32_t config;
	bool locked, faulted;
	uint64_t lock_start, lock_end;
	struct { uint64_t page, entry; } known[KNOWN];
	unsigned known_count;
} model_spaces[SPACES];

static struct model_slot {
	bool active, next, failed;      /* failed: nothing more is begun until that is cleared */
	uint64_t head, next_head;
	uint32_t config, next_config, affinity, next_affinity;
	uint32_t state;                 /* as the last clear left it */
} model_slots[SLOTS];

/* what was begun, in order */
static struct begun { unsigned slot, space; uint64_t head, table; } begun[4096];
static volatile unsigned begun_count;
static volatile bool by_hand;           /* chains end when the test says so */
static volatile bool deliver = true;    /* interrupts reach the driver */
static unsigned flushes_pt, flushes_mem;
static void (*irq_job)(void *, uint32_t), (*irq_mmu)(void *, uint32_t);
static volatile unsigned started;       /* HakiosMaliStart() */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }
boolean_t ml_set_interrupts_enabled(boolean_t enable __unused) { return TRUE; }
void HakiosMaliStart(void) { started++; }

static volatile uint32_t left_panel;            /* how often the picture has left the panel */
static volatile unsigned panel_looks, panel_leaves_after;
void hakios_tl(const char *format, ...) { (void)format; }

static unsigned rested;
void hakios_exynos_rests(uint32_t home);
void hakios_exynos_rests(uint32_t home) { rested += home == 0x2200; }

void
hakios_display_poll_settle(void)
{
	if (++panel_looks == panel_leaves_after) {
		left_panel++;
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context __unused)
{
	CHECK(!edge, "a level interrupt");
	*(intid == 333 ? &irq_job : &irq_mmu) = handler;
	CHECK(intid == 333 || intid == 334, "interrupt %u", intid);
	return KERN_SUCCESS;
}

void
hakios_test_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	CHECK(function == 0x82000410 && a1 == 1 && a2 == 0x18410204 && a3 == 2, "the secure call");
	CHECK(powered, "asked for once there is power");
	smcs++;
}

#define REG(r) regs[(r) / 4]

static void
chip_reset(void)
{
	bzero(regs, sizeof(regs));
	bzero(model_slots, sizeof(model_slots));
	bzero(model_spaces, sizeof(model_spaces));
	bzero(ready_now, sizeof(ready_now));
	bzero(moving, sizeof(moving));
	settled = false;
	REG(GPU_ID) = 0x90800010;
	REG(PRESENT(SHADERS)) = CORES;
	REG(PRESENT(TILER)) = REG(PRESENT(L2)) = 1;
	REG(GPU_AS_PRESENT) = 0xff;
	REG(GPU_LATEST_FLUSH_ID) = 5;
	REG(GPU_COHERENCY_ENABLE) = 31;
	bus_says = 0;
}

/* what the GPU finds at an address, by the driver's own tables; NULL: nothing, or not for writing */
static void *
walk(unsigned n, uint64_t va, bool write)
{
	struct model_space *m = &model_spaces[n];
	uint64_t *table = (uint64_t *)m->table, entry = 0;
	unsigned at;

	if (m->config != (uint32_t)AS_AARCH64_4K || table == NULL) {
		return NULL;
	}
	for (int level = 0; level < 4; level++) {
		entry = table[va >> (39 - 9 * level) & 511];
		if ((entry & 3) != 3) {
			entry = 0;
			break;
		}
		table = (uint64_t *)(entry & 0xfffffffff000ull);
	}
	for (at = 0; at < m->known_count && m->known[at].page != va >> 12; at++) {
	}
	if (at < m->known_count) {
		CHECK(m->known[at].entry == entry, "space %u uses what %#llx led to before", n, (unsigned long long)va);
	} else if (entry != 0 && at < KNOWN) {
		m->known[at].page = va >> 12;
		m->known[at].entry = entry;
		m->known_count++;
	}
	if (entry == 0 || (write && (entry & PTE_READ_ONLY))) {
		return NULL;
	}
	through_caches = (entry & 3 << 8) == 2 << 8;
	CHECK((entry & 0xfff & ~PTE_READ_ONLY) == (0x43 | (through_caches ? 2 : 3) << 8 | 3 << 10), "a page's entry: %#llx", (unsigned long long)entry);
	CHECK(!through_caches || (sight != BLIND && REG(GPU_COHERENCY_ENABLE) == 0), "shared with the processors, and it is not set up for that");
	return (char *)table + (va & 4095);
}

static unsigned pauses_asked;
static uint64_t goes_on_at;             /* what a chain that is paused gives as its rest; 0: its own start */

static void
slot_go(unsigned n)
{
	struct model_slot *s = &model_slots[n];

	if (s->active || !s->next || s->failed) {
		return;
	}
	s->head = s->next_head;
	s->config = s->next_config;
	s->affinity = s->next_affinity;
	s->active = true;
	s->next = false;
	REG(SLOT(n, JS_COMMAND_NEXT)) = 0;
	REG(SLOT(n, JS_HEAD_NEXT)) = REG(SLOT(n, JS_HEAD_NEXT) + 4) = 0;
	REG(SLOT(n, JS_STATUS)) = 8;
	CHECK(ready_now[SHADERS / 16] == CORES && s->affinity == CORES, "cores for a job: %#x of %#x", ready_now[0], s->affinity);
	CHECK(s->config >> 16 == 8 || (s->config & JS_NO_DESCRIPTOR_BACK), "a job's config %#x", s->config);
	if (s->config & JS_NO_DESCRIPTOR_BACK) {
		uint32_t *job = walk(s->config & 0xf, s->head, false);

		CHECK(n == 0 && job != NULL && (job[4] >> 1 & 0x7f) == 9, "the job that settles the cores");
		if (job != NULL && n == 0) {
			uint32_t *frame = walk(s->config & 0xf, *(uint64_t *)&job[10] & ~63ull, false);

			CHECK((job[10] & 63) == 1 && job[9] == 0x1003f && frame != NULL && frame[8] == 0x1f03ff && frame[10] == 0x1f03ff &&
			    frame[11] == 0x1000d000 && frame[32] == 0x04000000 && frame[33] == 0x06880098, "an empty picture");
		}
		settled = true;
		settles++;
	} else {
		CHECK(settled && ready_now[TILER / 16] == 1, "a job before the cores are settled");
		if (begun_count < 4096) {
			begun[begun_count] = (struct begun){ n, s->config & 0xf, s->head, model_spaces[s->config & 0xf].table };
			begun_count++;
		}
	}
}

static void
slot_end(unsigned n, uint32_t status)
{
	struct model_slot *s = &model_slots[n];

	CHECK(s->active, "slot %u ends what it runs", n);
	s->active = false;
	REG(SLOT(n, JS_STATUS)) = status;
	REG(JOB_INT_RAWSTAT) |= (status == 1 ? 1u : 0x10000u) << n;
	s->failed = status != 1;
	slot_go(n);
}

/* The chain a slot runs, carried out. 0: it does not end by itself. */
static uint32_t
slot_run(unsigned n)
{
	struct model_slot *s = &model_slots[n];
	unsigned space = s->config & 0xf;
	uint64_t at = s->head;

	while (at != 0) {
		uint32_t *job = walk(space, at, false);
		uint64_t *to;

		if (job != NULL && through_caches && sight != SEES) {
			return sight == LIES ? 0x58 : 0;
		}
		if (job == NULL) {
			to = NULL;
		} else if ((job[4] >> 1 & 0x7f) == 2) {
			at = *(uint64_t *)&job[8];
			to = walk(space, at, true);
		} else if ((job[4] >> 1 & 0x7f) == 9) {
			return 1;
		} else if ((job[4] >> 1 & 0x7f) == 1) {
			return job[8];                  /* (a test's own: how it ends) */
		} else {
			return 0x58;
		}
		if (to == NULL) {
			struct model_space *m = &model_spaces[space];

			if (m->config == AS_UNMAPPED) {
				return 0xc4;
			}
			if (!m->faulted) {
				m->faulted = true;
				REG(AS(space, AS_FAULTSTATUS)) = 0x3c3;
				REG(AS(space, AS_FAULTADDRESS)) = (uint32_t)at;
				REG(MMU_INT_RAWSTAT) |= 1u << space;
			}
			return 0;                       /* (it waits for the address to lead somewhere) */
		}
		*to = *(uint64_t *)&job[12];
		at = *(uint64_t *)&job[6];
	}
	return 1;
}

static void *
chip_thread(void *unused)
{
	for (;;) {
		bool job, mmu;

		pthread_mutex_lock(&model_lock);
		for (unsigned n = 0; n < SLOTS && powered; n++) {
			struct model_slot *s = &model_slots[n];
			uint32_t status;

			if (s->active && (!by_hand || (s->config & JS_NO_DESCRIPTOR_BACK)) && (status = slot_run(n)) != 0) {
				slot_end(n, status);
			}
		}
		job = powered && (REG(JOB_INT_RAWSTAT) & REG(JOB_INT_MASK)) != 0;
		mmu = powered && (REG(MMU_INT_RAWSTAT) & REG(MMU_INT_MASK)) != 0;
		pthread_mutex_unlock(&model_lock);
		if (deliver && mmu) {
			irq_mmu(NULL, 334);
		}
		if (deliver && job) {
			irq_job(NULL, 333);
		}
		usleep(20);
	}
	return unused;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t value;

	pthread_mutex_lock(&model_lock);
	if (address >= GPU && address < GPU + GPU_SIZE) {
		uint32_t r = (uint32_t)(address - GPU);

		CHECK(powered, "a look at the GPU's %#x without power", r);
		if (reset_looks > 0 && --reset_looks == 0 && !dead_chip) {
			chip_reset();
			REG(GPU_INT_RAWSTAT) = GPU_IRQ_RESET;
		}
		if (clean_looks > 0 && --clean_looks == 0) {
			REG(GPU_INT_RAWSTAT) |= GPU_IRQ_CLEANED;
		}
		value = r == GPU_COHERENCY_FEATURES ? sight != BLIND ? bus_says & 1 : 0 : REG(r);
		for (unsigned i = 0; i < 3; i++) {
			value = r == READY(i * 16) ? ready_now[i] : r == POWER_MOVING(i * 16) ? moving[i] : value;
		}
		if (moving_looks > 0 && --moving_looks == 0) {
			for (unsigned i = 0; i < 3; i++) {
				ready_now[i] ^= moving[i];
				moving[i] = 0;
			}
		}
	} else if (address >= PMU && address < PMU + PMU_SIZE) {
		value = address - PMU == PMU_G3D_STATUS ? powered : pmu_regs[(address - PMU) / 4];
	} else if (address >= CMU_TOP && address < CMU_TOP + 0x1000) {
		value = address - CMU_TOP == PLL_G3D_CON3 ? 0xa0000000u | 351 << 16 | 13 << 8 : top_regs[(address - CMU_TOP) / 4];
	} else {
		value = g3d_regs[(address - CMU_G3D) / 4];
	}
	pthread_mutex_unlock(&model_lock);
	return value;
}

static void
gpu_write(uint32_t r, uint32_t value)
{
	CHECK(powered, "%#x written to the GPU's %#x without power", value, r);
	if (r == GPU_INT_CLEAR || r == MMU_INT_CLEAR) {
		regs[r / 4 - 1] &= ~value;
		return;
	}
	if (r == JOB_INT_CLEAR) {
		uint32_t state = REG(JOB_INT_STATE);

		REG(JOB_INT_RAWSTAT) &= ~value;
		for (unsigned n = 0; n < SLOTS; n++) {
			if (value & 0x10001u << n) {
				state &= ~(0x10001u << n);
				state |= ((uint32_t)model_slots[n].active | (uint32_t)model_slots[n].next << 16) << n;
				if (value & 0x10000u << n) {
					model_slots[n].failed = false;
					slot_go(n);
				}
			}
		}
		REG(JOB_INT_STATE) = state;
		return;
	}
	CHECK(r != GPU_COHERENCY_ENABLE || !ready_now[L2 / 16], "how it shares is said before its cache has power");
	REG(r) = value;
	if (r == GPU_COMMAND) {
		reset_looks = value == GPU_SOFT_RESET || value == GPU_HARD_RESET ? NOT_YET : reset_looks;
		clean_looks = value == GPU_CLEAN_CACHES ? NOT_YET : clean_looks;
		resets += value == GPU_SOFT_RESET;
	}
	for (unsigned i = 0; i < 3; i++) {
		uint32_t change = r == POWER_ON(i * 16) ? value & ~ready_now[i] : r == POWER_OFF(i * 16) ? value & ready_now[i] : 0;

		if (change != 0) {
			CHECK(i == 2 || ready_now[2] == 1, "cores change with the L2 on");
			CHECK(moving_looks <= 0, "one change of power at a time");
			moving[i] = change;
			moving_looks = NOT_YET;
			settled = settled && !(r == POWER_OFF(L2));
		}
	}
	for (unsigned n = 0; n < SPACES; n++) {
		struct model_space *m = &model_spaces[n];

		if (r != AS(n, AS_COMMAND)) {
			continue;
		}
		if (value == AS_LOCK) {
			unsigned bits = (REG(AS(n, AS_LOCKADDR)) & 63) + 1;

			CHECK(bits >= 15 && bits <= 48, "a region of %u bits", bits);
			m->locked = true;
			m->lock_start = (REG(AS(n, AS_LOCKADDR)) & ~0xfffu) | (uint64_t)REG(AS(n, AS_LOCKADDR) + 4) << 32;
			CHECK((m->lock_start & ((1ull << bits) - 1)) == 0, "aligned to itself");
			m->lock_end = m->lock_start + (1ull << bits);
		} else if (value == AS_FLUSH_PT || value == AS_FLUSH_MEM) {
			CHECK(m->locked, "a flush of what is not locked");
			m->locked = false;
			*(value == AS_FLUSH_PT ? &flushes_pt : &flushes_mem) += 1;
			for (unsigned i = 0; i < m->known_count;) {
				if (m->known[i].page << 12 >= m->lock_start && m->known[i].page << 12 < m->lock_end) {
					m->known[i] = m->known[--m->known_count];
				} else {
					i++;
				}
			}
		} else if (value == AS_UPDATE) {
			uint64_t table = REG(AS(n, AS_TRANSTAB)) | (uint64_t)REG(AS(n, AS_TRANSTAB) + 4) << 32;

			CHECK(table == m->table || m->known_count == 0, "space %u set to other tables with the old ones' still known", n);
			m->table = table;
			m->config = REG(AS(n, AS_TRANSCFG));
			m->faulted = false;
		}
	}
	for (unsigned n = 0; n < SLOTS; n++) {
		struct model_slot *s = &model_slots[n];

		if (r == SLOT(n, JS_COMMAND_NEXT)) {
			CHECK(value != JS_START || !s->next, "slot %u: a next over a next", n);
			s->next = value == JS_START;
			s->next_head = REG(SLOT(n, JS_HEAD_NEXT)) | (uint64_t)REG(SLOT(n, JS_HEAD_NEXT) + 4) << 32;
			s->next_config = REG(SLOT(n, JS_CONFIG_NEXT));
			s->next_affinity = REG(SLOT(n, JS_AFFINITY_NEXT));
			slot_go(n);
		} else if (r == SLOT(n, JS_COMMAND) && value == JS_HARD_STOP) {
			stops++;
			if (s->active && !deaf) {
				slot_end(n, STATUS_TERMINATED);
			}
		} else if (r == SLOT(n, JS_COMMAND) && (value == 4 || value == 6)) {
			pauses_asked++;
			if (s->active && !deaf && (s->config >> 11 & 1) == (value == 6)) {
				REG(SLOT(n, JS_TAIL)) = (uint32_t)(goes_on_at != 0 ? goes_on_at : s->head);
				REG(SLOT(n, JS_TAIL) + 4) = (uint32_t)((goes_on_at != 0 ? goes_on_at : s->head) >> 32);
				slot_end(n, STATUS_PAUSED);
			}
		}
	}
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	pthread_mutex_lock(&model_lock);
	if (address >= GPU && address < GPU + GPU_SIZE) {
		gpu_write((uint32_t)(address - GPU), value);
	} else if (address >= PMU && address < PMU + PMU_SIZE) {
		pmu_regs[(address - PMU) / 4] = value;
		if (address - PMU == PMU_G3D_CONFIGURATION && (value & 1) != powered) {
			powered = value & 1;
			CHECK(!powered || ((top_regs[PLL_G3D_CON0 / 4] & 1u << 4) && (g3d_regs[G3D_MUX_USER / 4] & 1u << 4) &&
			    pmu_regs[PMU_G3D_OUT_SET / 4] == 2), "power with its clock there");
			CHECK(powered || !(REG(JOB_INT_MASK) | REG(MMU_INT_MASK)) || reset_looks == 0, "no power, and it may still interrupt");
			domain_cycles += powered;
			chip_reset();
		}
	} else if (address >= CMU_TOP && address < CMU_TOP + 0x1000) {
		top_regs[(address - CMU_TOP) / 4] = value;
	} else if (address >= SYSREG_G3D && address < SYSREG_G3D + 0x1000) {
		CHECK(powered && address - SYSREG_G3D == SYSREG_COHERENCY, "the bus's %#x", (unsigned)(address - SYSREG_G3D));
		bus_says = value;
	} else {
		g3d_regs[(address - CMU_G3D) / 4] = value;
	}
	pthread_mutex_unlock(&model_lock);
}

/* ---- programs of the test's --------------------------------------------------------------------------------- */

struct program {
	struct mali_space *space;
	volatile struct hakios_mali_shown shown;
	vm_offset_t page;
	uint64_t at;
	unsigned jobs;
};
#define JOB_AT(p, n)            ((p)->at + 128 * (n))
#define VALUES                  0x3000

static void
program(struct program *p, const char *name, bool first)
{
	bzero((void *)(uintptr_t)p, sizeof(*p));
	p->space = hakios_mali_space_new(100, name, first, &p->shown);
	CHECK(p->space != NULL, "a program");
	CHECK(kmem_alloc(NULL, &p->page, PAGE_SIZE, 0, 0) == KERN_SUCCESS, "memory");
	p->at = hakios_mali_address(p->space, PAGE_SIZE, 0);
	CHECK(hakios_mali_map(p->space, p->at, p->page, PAGE_SIZE, 0), "mapped");
	hakios_mali_mapped(p->space, p->at, PAGE_SIZE);
}

/* a chain that writes VALUE as the program's value number WHERE */
static uint64_t
writes(struct program *p, unsigned where, uint64_t value)
{
	unsigned n = p->jobs++ % 90;
	uint32_t *job = (uint32_t *)(p->page + 128 * n);

	bzero(job, 128);
	job[4] = 2u << 1 | 1u << 16;
	*(uint64_t *)&job[8] = p->at + VALUES + 8 * where;
	job[10] = 7;
	*(uint64_t *)&job[12] = value;
	return JOB_AT(p, n);
}

static uint64_t value_of(struct program *p, unsigned where) { return *(volatile uint64_t *)(p->page + VALUES + 8 * where); }

/* a chain that ends with a status, or never (0) */
static uint64_t
ends(struct program *p, uint32_t status)
{
	uint64_t at = writes(p, 0, 0);
	uint32_t *job = (uint32_t *)(p->page + (at - p->at));

	job[4] = 1u << 1 | 1u << 16;
	job[8] = status;
	return at;
}

static uint64_t
pass(struct program *p, uint64_t vertices, uint64_t pixels, uint64_t after_v, uint64_t after_f)
{
	struct hakios_mali_pass one;

	one.chain[VERTEX] = vertices;
	one.chain[FRAGMENT] = pixels;
	one.after[VERTEX] = after_v;
	one.after[FRAGMENT] = after_f;
	return hakios_mali_submit(p->space, &one, NULL, 0, NULL, 0, 0);
}

static bool
runs(unsigned slot, uint64_t head)
{
	pthread_mutex_lock(&model_lock);
	bool it = model_slots[slot].active && model_slots[slot].head == head;
	pthread_mutex_unlock(&model_lock);
	return it;
}

static bool
waits(unsigned slot, uint64_t head)
{
	pthread_mutex_lock(&model_lock);
	bool it = model_slots[slot].next && model_slots[slot].next_head == head;
	pthread_mutex_unlock(&model_lock);
	return it;
}

static bool
empty(unsigned slot)
{
	pthread_mutex_lock(&model_lock);
	bool it = !model_slots[slot].active && !model_slots[slot].next;
	pthread_mutex_unlock(&model_lock);
	return it;
}

/* what a slot runs, carried out now, or ended with a status */
static void
end(unsigned slot, uint32_t status)
{
	pthread_mutex_lock(&model_lock);
	CHECK(model_slots[slot].active, "slot %u runs something", slot);
	if (model_slots[slot].active) {
		slot_end(slot, status != 0 ? status : slot_run(slot));
	}
	pthread_mutex_unlock(&model_lock);
}

#define SOON(cond, ...) do { WAIT_FOR(cond, 2000); CHECK(cond, __VA_ARGS__); } while (0)
#define STAYS(cond, ...) do { usleep(4000); CHECK(cond, __VA_ARGS__); } while (0)

static void
bring(const char *args)
{
	pthread_t t;

	boot_args = args;
	powered = true;                 /* (as the phone's loader leaves it) */
	chip_reset();
	pthread_create(&t, NULL, chip_thread, NULL);
	hakios_mali_init();
	SOON(started == 1, "the service is started: %s", log_text);
	begun_count = 0;
}
#define ALWAYS_ON               "mali=1 mali_idle_ms=0"

/* ---- scenarios ---------------------------------------------------------------------------------------------- */

static void
comes_up(void)
{
	struct hakios_mali_info info;

	bring(ALWAYS_ON);
	CHECK(domain_cycles == 1 && smcs == 1 && resets == 1 && settles == 1, "power %u, secure calls %u, resets %u, settled %u",
	    domain_cycles, smcs, resets, settles);
	CHECK(logged("Mali 0x9080 r0p1, 11 shader cores (0x670077), 8 address spaces, 702 MHz"), "%s", log_text);
	CHECK(logged("first pass: done") && logged("wrote 0x1234567855aa33cc: right"), "%s", log_text);
	CHECK(hakios_mali_info(&info) && info.shader_present == CORES && info.passes == 64, "what the chip says");
	CHECK(REG(GPU_SHADER_CONFIG) == 1u << 29 && REG(GPU_JM_CONFIG) == 0xf0000, "its settings");
	CHECK(REG(AS(0, AS_MEMATTR)) == 0x8d8d8d8d && REG(AS(0, AS_TRANSCFG)) == 0x420001c6, "how it reads memory: %#x",
	    REG(AS(0, AS_TRANSCFG)));
}

/* the GPU sees the processors' caches: tried once, and every program's memory may be mapped for it, after a power cut too */
static void
sees_the_caches(void)
{
	struct mali_space *s;
	uint64_t address;
	static uint64_t page[PAGE_SIZE / 8] __attribute__((aligned(PAGE_SIZE)));
	static volatile struct hakios_mali_shown shown;
	struct hakios_mali_pass pass = { 0 };

	sight = SEES;
	bring("mali=1 mali_idle_ms=3");
	CHECK(hakios_mali_coherent() && logged("64 of 64 values right, 64 lines kept: the GPU sees them"), "%s", log_text);
	CHECK(domain_cycles == 1 && REG(GPU_COHERENCY_ENABLE) == 0 && bus_says == 3, "set up once: power %u", domain_cycles);
	s = hakios_mali_space_new(7, "seer", false, &shown);
	address = hakios_mali_address(s, PAGE_SIZE, 0);
	CHECK(hakios_mali_map(s, address, (uint64_t)page, PAGE_SIZE, HAKIOS_MALI_SHARED), "mapped");
	hakios_mali_mapped(s, address, PAGE_SIZE);
	SOON(!powered, "it sleeps");
	((uint32_t *)page)[4] = 2u << 1 | 1u << 16;
	page[4] = address + 0x100;
	page[6] = 77;
	pass.chain[HAKIOS_MALI_VERTEX] = address;
	CHECK(hakios_mali_wait(s, hakios_mali_submit(s, &pass, NULL, 0, NULL, 0, 0), 1000000) == HAKIOS_MALI_DONE && page[32] == 77,
	    "a job in shared memory after a power cut");
	hakios_mali_space_end(s);
	hakios_mali_space_free(s);
}

/* it says it can, and what it finds is not what is in the caches: from its reset on as one that cannot, and it works */
static void
says_it_sees(void)
{
	sight = LIES;
	bring(ALWAYS_ON);
	CHECK(!hakios_mali_coherent() && logged("0 of 64 values right") && logged("NOT seen by the GPU"), "%s", log_text);
	CHECK(domain_cycles == 2 && REG(GPU_COHERENCY_ENABLE) == 31, "power %u", domain_cycles);
	CHECK(first_try(), "and it works: %s", log_text);
}

static void
hangs_on_the_caches(void)
{
	sight = HANGS;
	bring(ALWAYS_ON);
	CHECK(!hakios_mali_coherent() && logged("NOT DONE"), "%s", log_text);
	CHECK(first_try(), "and it works: %s", log_text);
}

static void
caches_left_alone(void)
{
	sight = SEES;
	bring(ALWAYS_ON " mali_coherent=0");
	CHECK(!hakios_mali_coherent() && domain_cycles == 1 && REG(GPU_COHERENCY_ENABLE) == 31 && logged("left alone"), "%s", log_text);
}

static void
not_asked_for(void)
{
	struct hakios_mali_info info;

	boot_args = "";
	powered = true;
	hakios_mali_init();
	usleep(5000);
	CHECK(started == 0 && !hakios_mali_info(&info), "no GPU without mali=1");
	hakios_mali_quiesce();
	CHECK(powered, "and it is left as it is");
}

/* the vertices of the next frame beside the pixels of this one, and the next job in its slot before the last is over */
static void
side_by_side(void)
{
	struct program a;
	uint64_t v1, f1, v2, f2, v3, f3;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	v1 = writes(&a, 1, 11), f1 = writes(&a, 2, 12), v2 = writes(&a, 3, 13), f2 = writes(&a, 4, 14), v3 = writes(&a, 5, 15),
	f3 = writes(&a, 6, 16);
	CHECK(pass(&a, v1, f1, 0, 0) == 1 && pass(&a, v2, f2, 0, 1) == 2 && pass(&a, v3, f3, 2, 2) == 3, "numbered from 1");
	CHECK(runs(VERTEX, v1) && waits(VERTEX, v2) && empty(FRAGMENT), "vertices one after the other, no pixels yet");
	end(VERTEX, 0);
	SOON(runs(FRAGMENT, f1), "pixels once their vertices are done");
	CHECK(runs(VERTEX, v2), "beside the next vertices");
	STAYS(!waits(FRAGMENT, f2) && !waits(VERTEX, v3), "whose pixels wait for them, and what comes after waits for the pass");
	end(VERTEX, 0);
	SOON(waits(FRAGMENT, f2), "in the slot before it is needed, though it waits for what runs there");
	STAYS(empty(VERTEX), "the third pass is after all of the second");
	CHECK(a.shown.done == 0 && hakios_mali_wait(a.space, 1, 1000) == HAKIOS_MALI_LATE, "nothing is over yet");
	end(FRAGMENT, 0);
	SOON(a.shown.done == 1 && runs(FRAGMENT, f2), "the first is");
	end(FRAGMENT, 0);
	SOON(a.shown.done == 2 && runs(VERTEX, v3), "the second, and now the third");
	end(VERTEX, 0);
	SOON(runs(FRAGMENT, f3), "its pixels");
	end(FRAGMENT, 0);
	CHECK(hakios_mali_wait(a.space, 3, 1000000) == HAKIOS_MALI_DONE && a.shown.done == 3 && a.shown.failed == 0, "all over");
	for (unsigned i = 1; i <= 6; i++) {
		CHECK(value_of(&a, i) == 10 + i, "value %u", i);
	}
}

/* passes of one chain, and of none, are over in their order */
static void
in_order(void)
{
	struct program a;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	pass(&a, writes(&a, 1, 1), 0, 0, 0);
	pass(&a, 0, writes(&a, 2, 2), 0, 0);
	pass(&a, 0, 0, 0, 0);
	CHECK(!empty(VERTEX) && !empty(FRAGMENT), "two that have nothing to do with each other: at once");
	end(FRAGMENT, 0);
	STAYS(a.shown.done == 0, "the second is over, the first is not: none is said to be");
	end(VERTEX, 0);
	SOON(a.shown.done == 3, "now all three");
}

/* the window server's pass reads what two applications' draw: it begins when both are over, and holds up nobody */
static void
other_programs(void)
{
	struct program a, b, w;
	struct hakios_mali_pass one = { 0 };
	struct hakios_mali_other others[2];
	uint64_t shows, next;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	program(&b, "b", false);
	program(&w, "windows", true);
	b.jobs = 20;                    /* (jobs at addresses of their own: each program's begin where the others' do) */
	w.jobs = 40;
	pass(&a, 0, writes(&a, 1, 1), 0, 0);
	pass(&b, 0, writes(&b, 1, 1), 0, 0);
	others[0] = (struct hakios_mali_other){ a.space, 1 };
	others[1] = (struct hakios_mali_other){ b.space, 1 };
	shows = writes(&w, 1, 1);
	one.chain[FRAGMENT] = shows;
	CHECK(hakios_mali_submit(w.space, &one, others, 2, NULL, 0, 0) == 1, "taken");
	next = writes(&a, 2, 2);
	pass(&a, 0, next, 0, 0);
	end(FRAGMENT, 0);
	SOON(a.shown.done == 1, "a's is over");
	STAYS(!waits(FRAGMENT, shows) && !runs(FRAGMENT, shows), "b's is not: not begun");
	CHECK(waits(FRAGMENT, next), "a's next goes before it");
	end(FRAGMENT, 0);
	SOON(b.shown.done == 1 && runs(FRAGMENT, shows), "b's too: at once, a's next makes way");
	end(FRAGMENT, 0);
	end(FRAGMENT, 0);
	SOON(w.shown.done == 1 && value_of(&w, 1) == 1, "shown");

	/* and one that waits for a program that ends */
	pass(&b, ends(&b, 0), 0, 0, 0);
	pass(&a, 0, writes(&a, 1, 1), 0, 0);
	others[0].pass = 3;
	others[1].pass = 2;
	one.chain[FRAGMENT] = shows = writes(&w, 1, 2);
	CHECK(hakios_mali_submit(w.space, &one, others, 2, NULL, 0, 0) == 2, "taken");
	STAYS(!waits(FRAGMENT, shows), "not begun");
	end(VERTEX, 0x58);
	hakios_mali_space_free(b.space);
	STAYS(!waits(FRAGMENT, shows), "a is still to be waited for");
	end(FRAGMENT, 0);
	SOON(runs(FRAGMENT, shows), "and now it is not");
	end(FRAGMENT, 0);
	SOON(w.shown.done == 2 && value_of(&w, 1) == 2, "shown");
}

/* the window server draws into a picture that is still on the panel: its vertices run, its pixels wait, nobody else does */
static void
on_the_panel(void)
{
	struct program a, w;
	struct hakios_mali_pass one = { 0 };
	uint64_t shows, next, began;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	program(&w, "windows", true);
	w.jobs = 40;
	left_panel = 0;
	panel_leaves_after = 25;        /* (looks: 5 ms or more) */
	one.chain[VERTEX] = writes(&w, 2, 1);
	one.chain[FRAGMENT] = shows = writes(&w, 1, 1);
	CHECK(hakios_mali_submit(w.space, &one, NULL, 0, &left_panel, 1, 0) == 1, "taken, at once");
	CHECK(panel_looks == 0, "the vertices are not done: nobody looks at the panel, %u", panel_looks);
	next = writes(&a, 1, 1);
	pass(&a, 0, next, 0, 0);
	SOON(runs(FRAGMENT, next), "another program's pixels go on");
	end(FRAGMENT, 0);
	end(VERTEX, 0);
	CHECK(left_panel == 0 && !runs(FRAGMENT, shows), "still on the panel: not begun");
	SOON(runs(FRAGMENT, shows), "it left the panel: begun");
	CHECK(left_panel == 1 && panel_looks == 25, "%u looks", panel_looks);
	end(FRAGMENT, 0);
	SOON(w.shown.done == 1 && value_of(&w, 1) == 1, "shown");
	next = panel_looks;
	usleep(5000);
	CHECK(panel_looks == next, "nothing waits: nobody looks");

	/* a panel that never lets go: the pixels go all the same */
	left_panel = 0;
	panel_leaves_after = 0;
	one.chain[VERTEX] = 0;
	one.chain[FRAGMENT] = shows = writes(&w, 1, 2);
	began = now_us();
	CHECK(hakios_mali_submit(w.space, &one, NULL, 0, &left_panel, 1, 0) == 2, "taken");
	SOON(runs(FRAGMENT, shows), "begun");
	CHECK(now_us() - began >= HELD_MS * 1000 - 1000, "after %llu us", (unsigned long long)(now_us() - began));
	end(FRAGMENT, 0);
	SOON(w.shown.done == 2 && value_of(&w, 1) == 2, "shown");

	/* given to the display twice: once off the panel is not enough. And one that left it before the pass came waits for nothing */
	left_panel = UINT32_MAX;        /* (counts that have gone round) */
	panel_looks = 0;
	panel_leaves_after = 25;
	one.chain[FRAGMENT] = shows = writes(&w, 1, 3);
	CHECK(hakios_mali_submit(w.space, &one, NULL, 0, &left_panel, 1, 0) == 3, "taken");
	SOON(panel_looks >= 40, "looked on after it left once");
	CHECK(left_panel == 0 && !runs(FRAGMENT, shows), "%u: still to be shown: not begun", left_panel);
	left_panel = 1;
	SOON(runs(FRAGMENT, shows), "begun");
	end(FRAGMENT, 0);
	SOON(w.shown.done == 3, "shown");
	one.chain[FRAGMENT] = shows = writes(&w, 1, 4);
	CHECK(hakios_mali_submit(w.space, &one, NULL, 0, &left_panel, 1, 0) == 4, "taken");
	CHECK(runs(FRAGMENT, shows), "at once");
	end(FRAGMENT, 0);
	SOON(w.shown.done == 4, "shown");
}

/* both jobs of a slot end before the processor looks: one bit, two ends */
static void
two_ends(void)
{
	struct program a;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	for (unsigned i = 0; i < 3; i++) {
		pass(&a, writes(&a, i, i + 1), 0, 0, 0);
	}
	deliver = false;
	usleep(2000);
	end(VERTEX, 0);
	end(VERTEX, 0);
	deliver = true;
	SOON(a.shown.done == 2, "both are over: %llu", (unsigned long long)a.shown.done);
	end(VERTEX, 0);
	SOON(a.shown.done == 3, "and the third");

	/* the first ends well and the second badly */
	pass(&a, writes(&a, 1, 1), 0, 0, 0);
	pass(&a, writes(&a, 1, 1), 0, 0, 0);
	deliver = false;
	usleep(2000);
	end(VERTEX, 0);
	end(VERTEX, 0x58);
	deliver = true;
	SOON(a.shown.done == 5, "both are over");
	CHECK(hakios_mali_wait(a.space, 4, 0) == HAKIOS_MALI_DONE && hakios_mali_wait(a.space, 5, 0) == HAKIOS_MALI_FAILED, "each as it was");
}

static void
job_fails(void)
{
	struct program a, b;
	uint64_t next, pixels;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	program(&b, "b", false);
	pixels = writes(&a, 1, 1);
	pass(&a, writes(&a, 2, 2), pixels, 0, 0);
	next = writes(&b, 1, 7);
	pass(&b, next, 0, 0, 0);
	CHECK(waits(VERTEX, next), "another program's is next");
	end(VERTEX, 0x58);
	SOON(runs(VERTEX, next), "which runs all the same");
	SOON(a.shown.done == 1 && a.shown.failed == 1, "the pass has failed");
	STAYS(empty(FRAGMENT), "and its pixels are not drawn");
	end(VERTEX, 0);
	SOON(b.shown.done == 1 && b.shown.failed == 0 && value_of(&b, 1) == 7, "the other's is well");
	pass(&a, 0, writes(&a, 1, 9), 0, 0);
	end(FRAGMENT, 0);
	SOON(a.shown.done == 2 && a.shown.failed == 1 && value_of(&a, 1) == 9, "and so is its own next");
	SOON(logged("a chain of jobs failed: a (100), slot 1, pass 1: status 0x58"), "said: %s", log_text);
	CHECK(resets == 1, "no reset for that");
}

static void
bus_fault(void)
{
	struct program a;

	bring(ALWAYS_ON);
	program(&a, "a", false);
	pass(&a, ends(&a, 0x48), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 1, 2000000) == HAKIOS_MALI_FAILED, "failed");
	SOON(resets == 2, "a reset");
	pass(&a, writes(&a, 1, 5), writes(&a, 2, 6), 0, 0);
	CHECK(hakios_mali_wait(a.space, 2, 2000000) == HAKIOS_MALI_DONE && value_of(&a, 2) == 6, "and on it goes");
	CHECK(settles == 2, "the cores settled again");
}

static void
page_fault(void)
{
	struct program a, b;
	uint64_t shaders;

	bring(ALWAYS_ON);
	program(&a, "a", false);
	program(&b, "b", false);
	pass(&a, 0x40000000, 0, 0, 0);
	pass(&b, writes(&b, 1, 3), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 1, 2000000) == HAKIOS_MALI_FAILED, "a chain that is nowhere");
	CHECK(hakios_mali_wait(b.space, 1, 2000000) == HAKIOS_MALI_DONE && value_of(&b, 1) == 3, "is nobody else's trouble");
	SOON(logged("a page fault: a (100)") && logged("at 0x40000000"), "said: %s", log_text);
	pass(&a, writes(&a, 1, 4), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 2, 2000000) == HAKIOS_MALI_DONE && value_of(&a, 1) == 4, "the program goes on");

	/* code is not written, nor what is for reading only */
	shaders = hakios_mali_address(a.space, PAGE_SIZE, HAKIOS_MALI_CODE);
	CHECK(hakios_mali_map(a.space, shaders, a.page, PAGE_SIZE, HAKIOS_MALI_CODE), "mapped as code");
	hakios_mali_mapped(a.space, shaders, PAGE_SIZE);
	uint64_t at = writes(&a, 1, 8);
	*(uint64_t *)(a.page + (at - a.at) + 32) = shaders + VALUES + 8;
	pass(&a, at, 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 3, 2000000) == HAKIOS_MALI_FAILED && value_of(&a, 1) == 4, "no writing into code");
	CHECK(resets == 1 && stops == 0, "no reset for any of it");
}

static void
job_hangs(void)
{
	struct program a, b;

	bring("mali=1 mali_idle_ms=0 mali_job_ms=60");
	program(&a, "a", false);
	program(&b, "b", false);
	pass(&a, ends(&a, 0), 0, 0, 0);
	pass(&b, writes(&b, 1, 3), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 1, 3000000) == HAKIOS_MALI_FAILED, "stopped");
	CHECK(hakios_mali_wait(b.space, 1, 2000000) == HAKIOS_MALI_DONE && value_of(&b, 1) == 3, "the one behind it runs");
	CHECK(stops == 1 && resets == 1, "by a stop alone: %u stops, %u resets", stops, resets);
	SOON(logged("takes too long: stopped: a (100)"), "said: %s", log_text);
	CHECK(!logged("a chain of jobs failed"), "once");
}

static void
stop_not_heeded(void)
{
	struct program a, b;

	bring("mali=1 mali_idle_ms=0 mali_job_ms=60");
	program(&a, "a", false);
	program(&b, "b", false);
	deaf = true;
	pass(&a, ends(&a, 0), writes(&a, 1, 1), 0, 0);
	pass(&b, writes(&b, 1, 3), writes(&b, 2, 4), 0, 0);
	pass(&a, writes(&a, 3, 5), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 1, 3000000) == HAKIOS_MALI_FAILED, "failed");
	CHECK(hakios_mali_wait(b.space, 1, 2000000) == HAKIOS_MALI_DONE && value_of(&b, 2) == 4, "what waited runs after the reset");
	CHECK(hakios_mali_wait(a.space, 2, 2000000) == HAKIOS_MALI_DONE && value_of(&a, 3) == 5, "its own next too");
	CHECK(resets == 2 && value_of(&a, 1) == 0, "one reset more: %u", resets);
}

static void
chip_gone(void)
{
	struct program a, b;
	struct hakios_mali_info info;

	bring("mali=1 mali_idle_ms=0 mali_job_ms=60");
	program(&a, "a", false);
	program(&b, "b", false);
	deaf = dead_chip = true;
	pass(&a, ends(&a, 0), 0, 0, 0);
	pass(&b, writes(&b, 1, 3), 0, 0, 0);
	CHECK(hakios_mali_wait(b.space, 1, 5000000) == HAKIOS_MALI_FAILED, "nobody waits for ever");
	CHECK(pass(&b, writes(&b, 1, 3), 0, 0, 0) == 0 && !hakios_mali_info(&info), "nothing more is taken");
	SOON(!powered, "and it has no power");
	hakios_mali_space_free(a.space);
	hakios_mali_space_free(b.space);
}

/* more programs than address spaces: each its own memory at the same address */
static void
many_programs(void)
{
	static struct program p[20];
	bool same = true;

	bring(ALWAYS_ON);
	for (unsigned i = 0; i < 20; i++) {
		program(&p[i], "p", false);
		same &= p[i].at == p[0].at;
	}
	CHECK(same, "every program's addresses begin where the others' do");
	for (unsigned round = 1; round <= 5; round++) {
		for (unsigned i = 0; i < 20; i++) {
			pass(&p[i], writes(&p[i], 1, 100 * i + round), writes(&p[i], 2, 100 * i + round), 0, 0);
		}
		for (unsigned i = 0; i < 20; i++) {
			CHECK(hakios_mali_wait(p[i].space, round, 2000000) == HAKIOS_MALI_DONE && value_of(&p[i], 1) == 100 * i + round &&
			    value_of(&p[i], 2) == 100 * i + round, "program %u, round %u", i, round);
		}
	}
	CHECK(flushes_mem > 20, "written out before each goes: %u", flushes_mem);
	for (unsigned i = 0; i < 20; i++) {
		hakios_mali_space_free(p[i].space);
	}
	for (unsigned n = 0; n < SPACES; n++) {
		CHECK(spaces[n].owner == NULL || spaces[n].owner == own, "none is left in the chip");
	}
}

/*
 * the window server's pixels do not wait for another program's: what waits is taken out, what runs is paused and goes on
 * after; and a pause that comes too late hits nobody
 */
static void
makes_way(void)
{
	struct program a, b, w;
	uint64_t one, two, rest, mine, more, last;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "maps", false);
	program(&b, "icons", false);
	program(&w, "windows", true);
	one = writes(&a, 0, 1);
	two = writes(&b, 1, 2);
	rest = writes(&a, 2, 3);
	mine = writes(&w, 0, 4);
	more = writes(&w, 1, 5);
	last = writes(&a, 3, 6);

	/* maps runs, icons waits; the window server comes */
	pass(&a, 0, one, 0, 0);
	pass(&b, 0, two, 0, 0);
	SOON(runs(FRAGMENT, one) && waits(FRAGMENT, two), "two programs' pixels in the slot");
	goes_on_at = rest;
	pass(&w, 0, mine, 0, 0);
	SOON(runs(FRAGMENT, mine), "the window server's at once");
	CHECK(pauses_asked == 1 && stops == 0, "%u pauses, %u stops", pauses_asked, stops);
	CHECK(a.shown.done == 0 && b.shown.done == 0 && a.shown.failed == 0, "nothing of theirs is over, nothing failed");
	/* a second picture while one of the others waits again: it is taken out, and nobody is paused */
	SOON(waits(FRAGMENT, two) || waits(FRAGMENT, rest), "one of them waits again");
	pass(&w, 0, more, 0, 0);
	SOON(waits(FRAGMENT, more), "the window server's next is the next");
	end(FRAGMENT, 0);
	SOON(runs(FRAGMENT, more) && w.shown.done == 1, "one after the other");
	end(FRAGMENT, 0);
	for (unsigned i = 0; i < 2; i++) {
		SOON(!empty(FRAGMENT), "the others again");
		CHECK(runs(FRAGMENT, two) || runs(FRAGMENT, rest), "maps goes on from where it was");
		end(FRAGMENT, 0);
	}
	SOON(a.shown.done == 1 && b.shown.done == 1 && w.shown.done == 2 && pauses_asked == 1, "all over");
	CHECK(value_of(&a, 2) == 3 && value_of(&b, 1) == 2 && a.shown.failed == 0 && b.shown.failed == 0, "and well");

	/* one that does not heed it is waited for, as before */
	deaf = true;
	pass(&a, 0, last, 0, 0);
	SOON(runs(FRAGMENT, last), "maps again");
	pass(&w, 0, mine, 0, 0);
	SOON(waits(FRAGMENT, mine), "behind it");
	STAYS(runs(FRAGMENT, last) && pauses_asked == 2, "asked once: %u", pauses_asked);
	deaf = false;
	end(FRAGMENT, 0);
	SOON(runs(FRAGMENT, mine) && a.shown.done == 2, "then the window server's");
	end(FRAGMENT, 0);
	SOON(w.shown.done == 3 && a.shown.failed == 0, "over");
	CHECK(strstr(log_text, "failed") == NULL, "nothing said to have failed: %s", log_text);
}

/* the window server's go first, the others take turns */
static void
turns(void)
{
	struct program a, b, w;
	uint64_t at[4];

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	program(&b, "b", false);
	program(&w, "windows", true);
	for (unsigned i = 0; i < 4; i++) {
		pass(&a, writes(&a, i, i), 0, 0, 0);
	}
	at[0] = writes(&b, 0, 1);
	pass(&b, at[0], 0, 0, 0);
	at[1] = writes(&w, 0, 1);
	pass(&w, at[1], 0, 0, 0);
	for (unsigned i = 0; i < 6; i++) {
		SOON(!empty(VERTEX), "something runs");
		end(VERTEX, 0);
	}
	SOON(a.shown.done == 4 && b.shown.done == 1 && w.shown.done == 1, "all over");
	CHECK(begun[2].table == w.space->tables, "a's two were in the slot; then the window server's: %d", begun[2].table == b.space->tables);
	CHECK(begun[3].table == b.space->tables, "then b's, before the rest of a's: %d", begun[3].table == a.space->tables);
}

static void
power_goes_and_comes(void)
{
	struct program a;
	vm_offset_t more;
	uint64_t at;

	bring("mali=1 mali_idle_ms=30");
	program(&a, "a", false);
	pass(&a, writes(&a, 1, 1), 0, 0, 0);
	CHECK(hakios_mali_wait(a.space, 1, 2000000) == HAKIOS_MALI_DONE, "done");
	SOON(!powered, "off when idle");
	SOON(!(top_regs[PLL_G3D_CON0 / 4] & 1u << 4) && !(g3d_regs[G3D_MUX_USER / 4] & 1u << 4), "its clock too");
	STAYS(!powered, "and it stays off");
	/* memory changes hands meanwhile */
	CHECK(kmem_alloc(NULL, &more, PAGE_SIZE, 0, 0) == KERN_SUCCESS, "memory");
	at = hakios_mali_address(a.space, PAGE_SIZE, 0);
	CHECK(hakios_mali_map(a.space, at, more, PAGE_SIZE, 0), "mapped");
	hakios_mali_mapped(a.space, at, PAGE_SIZE);
	for (unsigned round = 2; round < 8; round++) {
		uint64_t job = writes(&a, 1, 0);

		*(uint64_t *)(a.page + (job - a.at) + 32) = at + 8 * round;
		*(uint64_t *)(a.page + (job - a.at) + 48) = round;
		pass(&a, job, writes(&a, 2, round), 0, 0);
		CHECK(hakios_mali_wait(a.space, round, 2000000) == HAKIOS_MALI_DONE, "round %u", round);
		CHECK(((volatile uint64_t *)more)[round] == round && value_of(&a, 2) == round, "its values");
		if (round & 1) {
			SOON(!powered, "off again");
		}
	}
	CHECK(domain_cycles >= 4 && settles == domain_cycles && smcs == domain_cycles, "%u times on, settled %u", domain_cycles, settles);
	hakios_mali_unmap(a.space, at, PAGE_SIZE);
	hakios_mali_space_free(a.space);
}

static void
memory(void)
{
	struct program a;
	struct { uint64_t at, size; uint32_t flags; } held[200] = { 0 };
	unsigned made = 0, freed = 0;

	bring(ALWAYS_ON);
	program(&a, "a", false);
	CHECK(hakios_mali_address(a.space, 0, 0) == 0 && hakios_mali_address(a.space, 5ull << 30, 0) == 0 &&
	    hakios_mali_address(a.space, 17u << 20, HAKIOS_MALI_CODE) == 0, "refused");
	srand(1);
	for (unsigned i = 0; i < 20000; i++) {
		unsigned n = (unsigned)rand() % 200;

		if (held[n].at != 0) {
			hakios_mali_address_free(a.space, held[n].at, held[n].size);
			held[n].at = 0;
			freed++;
			continue;
		}
		held[n].size = 1 + (uint64_t)rand() % (i % 7 == 0 ? 60u << 20 : 300000);
		held[n].flags = i % 3 == 0 ? HAKIOS_MALI_CODE : 0;
		held[n].size = held[n].flags ? MIN(held[n].size, 16u << 20) : held[n].size;
		held[n].at = hakios_mali_address(a.space, held[n].size, held[n].flags);
		if (held[n].at == 0) {
			continue;
		}
		made++;
		CHECK((held[n].at & PAGE_MASK) == 0 && held[n].at >= 0x2000000 && held[n].at + held[n].size < 1ull << 32, "where it may be");
		CHECK(!held[n].flags || held[n].at >> 24 == (held[n].at + held[n].size - 1) >> 24, "code across a 16 MB line");
		for (unsigned k = 0; k < 200; k++) {
			CHECK(k == n || held[k].at == 0 || held[k].at + held[k].size <= held[n].at || held[n].at + held[n].size <= held[k].at,
			    "two buffers in one place");
		}
	}
	CHECK(made > 5000 && freed > 5000, "%u made", made);
	for (unsigned n = 0; n < 200; n++) {
		if (held[n].at != 0) {
			hakios_mali_address_free(a.space, held[n].at, held[n].size);
		}
	}
	hakios_mali_address_free(a.space, a.at, PAGE_SIZE);
	CHECK(a.space->holes != NULL && a.space->holes->next == NULL && a.space->holes->start == ADDRESSES_START &&
	    a.space->holes->size == ADDRESSES_END - ADDRESSES_START, "all of it one hole again");
	CHECK(!hakios_mali_map(a.space, 0x1000, a.page, 4096, 0) && !hakios_mali_map(a.space, 0xfffff000, a.page, 8192, 0) &&
	    !hakios_mali_map(a.space, 0x2000000, a.page + 1, 4096, 0), "no mapping outside");
}

/* pages taken away and others put at the same address while the program draws: the chip is told each time */
static void
remapped(void)
{
	struct program a;
	vm_offset_t pages[2];
	uint64_t at;

	bring(ALWAYS_ON);
	program(&a, "a", false);
	CHECK(kmem_alloc(NULL, &pages[0], PAGE_SIZE, 0, 0) == 0 && kmem_alloc(NULL, &pages[1], PAGE_SIZE, 0, 0) == 0, "memory");
	at = hakios_mali_address(a.space, PAGE_SIZE, 0);
	for (unsigned round = 1; round <= 20; round++) {
		uint64_t job = writes(&a, 1, 0);

		CHECK(hakios_mali_map(a.space, at, pages[round & 1], PAGE_SIZE, 0), "mapped");
		hakios_mali_mapped(a.space, at, PAGE_SIZE);
		*(uint64_t *)(a.page + (job - a.at) + 32) = at + 0x2008;
		*(uint64_t *)(a.page + (job - a.at) + 48) = round;
		pass(&a, job, 0, 0, 0);
		CHECK(hakios_mali_wait(a.space, round, 2000000) == HAKIOS_MALI_DONE, "round %u", round);
		CHECK(*(volatile uint64_t *)(pages[round & 1] + 0x2008) == round, "in the page that is there now");
		hakios_mali_unmap(a.space, at, PAGE_SIZE);
	}
}

static void *
more_than_fit(void *of)
{
	struct program *a = of;

	for (unsigned i = 0; i < 80; i++) {
		pass(a, writes(a, 1, i), 0, 0, 0);
	}
	__atomic_store_n(&a->jobs, 1000, __ATOMIC_SEQ_CST);
	return NULL;
}

static void
full(void)
{
	struct program a;
	pthread_t t;

	bring(ALWAYS_ON);
	by_hand = true;
	program(&a, "a", false);
	pthread_create(&t, NULL, more_than_fit, &a);
	SOON(hakios_mali_given(a.space) == 64, "64 are taken");
	STAYS(hakios_mali_given(a.space) == 64, "and no more");
	end(VERTEX, 0);
	SOON(hakios_mali_given(a.space) == 65, "one ends, one is taken");
	by_hand = false;
	SOON(a.jobs == 1000, "the rest");
	pthread_join(t, NULL);
	CHECK(hakios_mali_wait(a.space, 80, 2000000) == HAKIOS_MALI_DONE, "all over");
}

/* a program ends with passes under way and more waiting: the first end, the others are not begun */
static void
program_ends(void)
{
	struct program a, b;
	unsigned before;

	bring("mali=1 mali_idle_ms=0 mali_job_ms=60");
	program(&a, "a", false);
	program(&b, "b", false);
	for (unsigned i = 0; i < 30; i++) {
		pass(&a, ends(&a, 0), writes(&a, 1, 1), 0, 0);
	}
	before = begun_count;
	hakios_mali_space_end(a.space);
	CHECK(hakios_mali_wait(a.space, 30, 0) != HAKIOS_MALI_LATE && a.shown.done == 30, "nobody waits for it");
	CHECK(pass(&a, writes(&a, 1, 1), 0, 0, 0) == 0, "and it is given nothing more");
	hakios_mali_space_free(a.space);
	CHECK(begun_count <= before + 1, "nothing of it is begun any more: %u, %u", before, begun_count);
	pass(&b, writes(&b, 1, 2), 0, 0, 0);
	CHECK(hakios_mali_wait(b.space, 1, 2000000) == HAKIOS_MALI_DONE, "the others go on");
}

/* a program waits for a pass that is not begun any more, its own program having ended: it goes on */
static void
waits_for_one_that_ends(void)
{
	struct program a, b;
	struct hakios_mali_pass one = { 0 };
	struct hakios_mali_other never = { 0 };

	bring("mali=1 mali_idle_ms=0");
	program(&a, "a", false);
	program(&b, "b", true);
	/* (a's only pass waits for the panel, so nothing of it is in a slot and no interrupt will come) */
	one.chain[0] = ends(&a, 0);
	left_panel = 0;
	CHECK(hakios_mali_submit(a.space, &one, NULL, 0, &left_panel, 1, 0) == 1, "taken");
	never = (struct hakios_mali_other){ a.space, 1 };
	one.chain[0] = 0;
	one.chain[1] = writes(&b, 1, 5);
	CHECK(hakios_mali_submit(b.space, &one, &never, 1, NULL, 0, 0) == 1, "taken");
	hakios_mali_space_end(a.space);
	CHECK(hakios_mali_wait(b.space, 1, 20000) == HAKIOS_MALI_DONE && value_of(&b, 1) == 5, "it goes on at once");
	hakios_mali_space_free(a.space);
}

/* a pass waits for one that never comes: what stands in the way is said, once, and it goes on when that is over */
static void
standstill(void)
{
	struct program a, b;
	struct hakios_mali_pass one = { 0 };
	struct hakios_mali_other never;

	bring("mali=1 mali_idle_ms=0");
	program(&a, "a", false);
	program(&b, "b", true);
	never = (struct hakios_mali_other){ a.space, 1 };
	one.chain[1] = writes(&b, 1, 5);
	CHECK(hakios_mali_submit(b.space, &one, &never, 1, NULL, 0, 0) == 1, "taken");
	SOON(logged("A STANDSTILL"), "said");
	SOON(logged("standstill: b "), "whose it is: %s", log_text);
	CHECK(hakios_mali_wait(b.space, 1, 0) == HAKIOS_MALI_LATE, "not begun");
	pass(&a, writes(&a, 1, 1), 0, 0, 0);
	CHECK(hakios_mali_wait(b.space, 1, 2000000) == HAKIOS_MALI_DONE, "it goes on");
}

static void
run_ends(void)
{
	struct program a;

	bring(ALWAYS_ON);
	program(&a, "a", false);
	pass(&a, ends(&a, 0), 0, 0, 0);
	usleep(3000);
	deliver = false;
	hakios_mali_quiesce();
	CHECK(!powered && resets == 2, "stopped, then without power");
}

static void
no_answer(void)
{
	pthread_t t;

	boot_args = ALWAYS_ON;
	powered = dead_chip = true;
	pthread_create(&t, NULL, chip_thread, NULL);
	hakios_mali_init();
	SOON(logged("NO GPU for the rest of this run"), "%s", log_text);
	CHECK(started == 0 && !powered, "no service, no power");
}

/* six programs from threads of their own, memory coming and going, some jobs bad, the power off now and then */
static volatile bool stress_stop;
static void *
stress_thread(void *of)
{
	unsigned seed = (unsigned)(uintptr_t)of, bad = 0;
	struct program p;
	uint64_t last = 0, faults = 0;

	program(&p, "p", seed == 1);
	while (!stress_stop) {
		unsigned kind = (unsigned)rand_r(&seed) % 40;
		uint64_t v = kind == 0 ? 0x60000000 : kind == 1 ? ends(&p, 0x58) : writes(&p, 1, last + 1);
		uint64_t n = pass(&p, v, kind < 30 ? writes(&p, 2, last + 1) : 0, kind & 1 ? last : 0, last);

		CHECK(n == last + 1, "its number");
		faults += kind < 2;
		last = n;
		if (rand_r(&seed) % 3 == 0) {
			int result = hakios_mali_wait(p.space, n, 5000000);

			CHECK(result == (kind < 2 ? HAKIOS_MALI_FAILED : HAKIOS_MALI_DONE), "pass %llu of kind %u: %d",
			    (unsigned long long)n, kind, result);
			CHECK(kind < 2 || value_of(&p, 1) == n, "its value");
			bad += kind < 2;
		}
		if (rand_r(&seed) % 8 == 0) {
			uint64_t at = hakios_mali_address(p.space, PAGE_SIZE, 0);

			CHECK(at != 0 && hakios_mali_map(p.space, at, p.page, PAGE_SIZE, HAKIOS_MALI_READ_ONLY), "mapped");
			hakios_mali_mapped(p.space, at, PAGE_SIZE);
			hakios_mali_unmap(p.space, at, PAGE_SIZE);
			hakios_mali_address_free(p.space, at, PAGE_SIZE);
		}
		if (rand_r(&seed) % 16 == 0) {
			usleep((useconds_t)rand_r(&seed) % 12000);
		}
	}
	CHECK(hakios_mali_wait(p.space, last, 5000000) != HAKIOS_MALI_LATE && p.shown.done == last, "all over");
	CHECK((p.shown.failed != 0) == (faults != 0), "what failed is said");
	hakios_mali_space_free(p.space);
	return (void *)(uintptr_t)last;
}

static void
stress(void)
{
	pthread_t t[6];
	uint64_t all = 0;

	bring("mali=1 mali_idle_ms=3");
	for (uintptr_t i = 0; i < 6; i++) {
		pthread_create(&t[i], NULL, stress_thread, (void *)(i + 1));
	}
	sleep(3);
	stress_stop = true;
	for (unsigned i = 0; i < 6; i++) {
		void *n;

		pthread_join(t[i], &n);
		all += (uintptr_t)n;
	}
	CHECK(all > 1000 && resets == domain_cycles, "%llu passes, %u resets", (unsigned long long)all, resets);
	fprintf(stderr, "(%llu passes, power on %u times)\n", (unsigned long long)all, domain_cycles);
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
	{ "comes_up", comes_up }, { "not_asked_for", not_asked_for }, { "side_by_side", side_by_side },
	{ "other_programs", other_programs }, { "on_the_panel", on_the_panel }, { "in_order", in_order },
	{ "two_ends", two_ends }, { "job_fails", job_fails }, { "bus_fault", bus_fault }, { "page_fault", page_fault },
	{ "job_hangs", job_hangs }, { "stop_not_heeded", stop_not_heeded }, { "chip_gone", chip_gone },
	{ "many_programs", many_programs }, { "turns", turns }, { "makes_way", makes_way }, { "power_goes_and_comes", power_goes_and_comes },
	{ "memory", memory }, { "remapped", remapped }, { "full", full }, { "program_ends", program_ends }, { "waits_for_one_that_ends", waits_for_one_that_ends }, { "standstill", standstill },
	{ "run_ends", run_ends },
	{ "no_answer", no_answer }, { "stress", stress }, { "sees_the_caches", sees_the_caches }, { "says_it_sees", says_it_sees },
	{ "hangs_on_the_caches", hangs_on_the_caches }, { "caches_left_alone", caches_left_alone },
};

int
main(int argc, char **argv)
{
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			if (failures != 0) {
				fprintf(stderr, "the log:\n%s", log_text);
			}
			printf("mali_driver_test %s: %s\n", argv[1], failures == 0 ? "ok" : "FAILED");
			fflush(stdout);
			_exit(failures != 0);
		}
	}
	return argc < 2 ? 0 : 2;
}
