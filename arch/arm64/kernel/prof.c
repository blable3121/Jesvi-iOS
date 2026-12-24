/*
 * A sampling profiler for one process (boot-arg hakios_prof=NAME, e.g. backboardd): about 1000 times a second each other
 * CPU running a thread of that process is interrupted (cpu_xcall) and the PC it was at is counted -- the user PC, or
 * the kernel PC when the thread was in the kernel. Every hakios_prof_secs (default 10) the log gets the 240 commonest PCs
 * ("dprof: PC count": a user PC marked u, the return address beside it l, a kernel PC k, its caller's c, and theirs
 * d and e: whose work it was, where interrupts come on again) and the
 * process's images outside the shared cache with their load addresses and the cache's slide, so the PCs can be named
 * on the host (ipsw dyld a2s for the cache, nm for our own libraries). A cross-call waits while the CPU has interrupts
 * off, so time spent so (a switch, a spin lock's hold) is counted where they come on again: current_thread() called
 * from _enable_preemption() or ml_set_interrupts_enabled() high in the list is that, not those functions' own cost. After Data A Live's pandora_prof.c (ShueiTsuki/data-a-live), without its call stacks.
 */
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/kalloc.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <mach/arm/thread_status.h>
#include <arm64/proc_reg.h>
#include <kdp/kdp_dyld.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern char *proc_name_address(void *p);
extern lck_mtx_t tasks_threads_lock;
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern kern_return_t cpu_xcall(int cpu_number, broadcastFunc func, void *param);

#define PROF_CPUS       8
#define PROF_LINES      240             /* the commonest of them, said every period */
#define PROF_SLOTS      8192u           /* distinct PCs a period */

static struct {
	uint64_t pc;
	uint32_t count;
} *prof_pcs;
static uint64_t prof_samples, prof_user, prof_lost;
static task_t prof_task;
/* boot-arg hakios_prof_main=1: the process's main thread alone (its first: the task's oldest thread) -- SpringBoard's
 * turn of 200 ms when an application opens, without its other threads' samples beside it */
static uint32_t prof_main_only;
static thread_t prof_main;
static char prof_name[17];
static int prof_param = 1;
static LCK_GRP_DECLARE(prof_grp, "hakios_prof");
static LCK_SPIN_DECLARE(prof_lock, &prof_grp);

static void
prof_count(uint64_t pc)
{
	uint32_t h = (uint32_t)((pc >> 2) * 2654435761u);

	lck_spin_lock(&prof_lock);
	for (uint32_t i = 0; i < 16; i++) {
		uint32_t k = (h + i) % PROF_SLOTS;

		if (prof_pcs[k].pc == pc || prof_pcs[k].pc == 0) {
			prof_pcs[k].pc = pc;
			prof_pcs[k].count++;
			lck_spin_unlock(&prof_lock);
			return;
		}
	}
	prof_lost++;
	lck_spin_unlock(&prof_lock);
}

/*
 * Boot-arg hakios_prof_chains=1 beside hakios_prof=NAME: every function a sample's thread is inside of is counted, not
 * only the innermost, once a sample ("dprof: i ADDRESS COUNT", return addresses): what a whole piece of work costs. The
 * user stack is read by its physical pages, as nothing may fault in an interrupt; it ends where one is not there.
 */
#define CHAIN_SLOTS     32768u
#define CHAIN_LINES     900
#define CHAIN_FRAMES    96
static struct {
	uint64_t pc;
	uint32_t count;
} *chain_pcs;
extern pmap_paddr_t pmap_find_pa(pmap_t map, addr64_t va);

static uint64_t
chain_word(pmap_t pmap, uint64_t va)
{
	const pmap_paddr_t pa = (va & 7) == 0 && va != 0 ? pmap_find_pa(pmap, va) : 0;

	return pa != 0 ? ml_phys_read_double_64(pa) : 0;
}

static void
chain_count(const arm_saved_state_t *st)
{
	const pmap_t pmap = get_task_pmap(prof_task);
	uint64_t seen[CHAIN_FRAMES], fp = get_saved_state_fp(st) & 0x0000ffffffffffffull;
	unsigned count = 0;

	seen[count++] = get_saved_state_pc(st) & 0x0000ffffffffffffull;
	while (count < CHAIN_FRAMES) {
		const uint64_t up = chain_word(pmap, fp) & 0x0000ffffffffffffull, pc = chain_word(pmap, fp + 8) & 0x0000ffffffffffffull;
		bool again = pc == 0;

		for (unsigned i = 0; i < count && !again; i++) {
			again = seen[i] == pc;
		}
		if (!again) {
			seen[count++] = pc;
		}
		if (pc == 0 || up <= fp) {
			break;
		}
		fp = up;
	}
	lck_spin_lock(&prof_lock);
	for (unsigned n = 0; n < count; n++) {
		uint32_t h = (uint32_t)((seen[n] >> 2) * 2654435761u);

		for (uint32_t i = 0; i < 16; i++) {
			uint32_t k = (h + i) % CHAIN_SLOTS;

			if (chain_pcs[k].pc == seen[n] || chain_pcs[k].pc == 0) {
				chain_pcs[k].pc = seen[n];
				chain_pcs[k].count++;
				break;
			}
		}
	}
	lck_spin_unlock(&prof_lock);
}

/* (only what was in a sample of every hundred: the lines are many) */
static void
chain_report(void)
{
	uint32_t least = 4, said = 0;

	for (uint32_t k = 0; k < CHAIN_SLOTS && said < CHAIN_LINES; k++) {
		if (chain_pcs[k].count >= least) {
			hakios_tl("dprof: i %#llx %u\n", chain_pcs[k].pc, chain_pcs[k].count);
			if (++said % 64 == 0) {
				delay_for_interval(2, NSEC_PER_MSEC);   /* (the log's reader) */
			}
		}
		chain_pcs[k].pc = chain_pcs[k].count = 0;
	}
}

/*
 * Boot-arg hakios_pmu=1 (or 2) beside hakios_prof=NAME: the core's own counters (the ARMv8 PMU, as Linux's perf reads
 * them) read at each sample as well, and what they counted since the last sample of the same CPU added to the thread
 * found there both times -- when it has not been switched out between them (its c_switch the same) and the samples are
 * at most 3 ms apart: what that thread did in that time. Each report then has a line a thread: its cycles (on the big
 * cores and on the small ones), instructions, and per thousand instructions the events of the set -- 1: L1D refills,
 * L2 refills, last-level misses (reads), and the cycles the back end and the front end stalled; 2: L1I refills, data
 * and instruction TLB walks, mispredicted branches, L3 refills; 3: instruction and data TLB refills, of the first level and
 * of the second. Why the window server's or
 * SpringBoard's main thread takes 250 ms to open an application on a 2.4 GHz Cortex-A78: few instructions a cycle
 * (waiting on memory) or many instructions (work done that need not be).
 */
#define PMU_THREADS     48
static uint32_t pmu_set;
static uint32_t pmu_ready[PROF_CPUS];
static struct {
	thread_t thread;
	uint32_t c_switch;
	uint64_t at, cyc, ev[6];
} pmu_last[PROF_CPUS];
static struct {
	uint64_t tid, cycBig, cycSmall, ev[6], samples;
	uint32_t kcycOf[PROF_CPUS], kinstOf[PROF_CPUS];         /* thousands, by core: one kind's caches are not another's */
} pmu_threads[PMU_THREADS];

static void
pmu_program(void)
{
	static const uint32_t sets[3][6] = {
		{ 0x08, 0x03, 0x17, 0x37, 0x24, 0x23 },      /* INST_RETIRED, L1D_CACHE_REFILL, L2D_CACHE_REFILL, LL_CACHE_MISS_RD, STALL_BACKEND, STALL_FRONTEND */
		{ 0x08, 0x01, 0x34, 0x35, 0x10, 0x2a },      /* INST_RETIRED, L1I_CACHE_REFILL, DTLB_WALK, ITLB_WALK, BR_MIS_PRED, L3D_CACHE_REFILL */
		{ 0x08, 0x02, 0x05, 0x2d, 0x2e, 0x26 },      /* INST_RETIRED, L1I_TLB_REFILL, L1D_TLB_REFILL, L2D_TLB_REFILL, L2I_TLB_REFILL, L1I_TLB */
	};
	const uint32_t *e = sets[pmu_set == 2 || pmu_set == 3 ? pmu_set - 1 : 0];

	hakios_tl("dpmu: core %d: midr %#llx, events %#llx %#llx, pages %#llx\n", cpu_number(), __builtin_arm_rsr64("MIDR_EL1"),
	    __builtin_arm_rsr64("PMCEID0_EL0"), __builtin_arm_rsr64("PMCEID1_EL0"), __builtin_arm_rsr64("ID_AA64MMFR0_EL1"));

	__builtin_arm_wsr64("PMCNTENCLR_EL0", 0xffffffffull);
	__builtin_arm_wsr64("PMINTENCLR_EL1", 0xffffffffull);
	__builtin_arm_wsr64("PMEVTYPER0_EL0", e[0]);
	__builtin_arm_wsr64("PMEVTYPER1_EL0", e[1]);
	__builtin_arm_wsr64("PMEVTYPER2_EL0", e[2]);
	__builtin_arm_wsr64("PMEVTYPER3_EL0", e[3]);
	__builtin_arm_wsr64("PMEVTYPER4_EL0", e[4]);
	__builtin_arm_wsr64("PMEVTYPER5_EL0", e[5]);
	__builtin_arm_wsr64("PMCCFILTR_EL0", 0);
	/* E (enable), LC (a 64-bit cycle counter) */
	__builtin_arm_wsr64("PMCR_EL0", (__builtin_arm_rsr64("PMCR_EL0") & ~0xffull) | 1u | (1u << 6));
	__builtin_arm_wsr64("PMCNTENSET_EL0", 0x8000003full);
	__builtin_arm_isb(15);
}

static void
pmu_sample(thread_t th, int cpu, bool big)
{
	uint64_t cyc, ev[6], now = mach_absolute_time();

	if (cpu < 0 || cpu >= PROF_CPUS) {
		return;
	}
	if (!pmu_ready[cpu]) {
		pmu_program();
		pmu_ready[cpu] = 1;
		pmu_last[cpu].thread = THREAD_NULL;
	}
	cyc = __builtin_arm_rsr64("PMCCNTR_EL0");
	ev[0] = __builtin_arm_rsr64("PMEVCNTR0_EL0");
	ev[1] = __builtin_arm_rsr64("PMEVCNTR1_EL0");
	ev[2] = __builtin_arm_rsr64("PMEVCNTR2_EL0");
	ev[3] = __builtin_arm_rsr64("PMEVCNTR3_EL0");
	ev[4] = __builtin_arm_rsr64("PMEVCNTR4_EL0");
	ev[5] = __builtin_arm_rsr64("PMEVCNTR5_EL0");
	static uint64_t within;
	if (within == 0) {
		nanoseconds_to_absolutetime(3 * NSEC_PER_MSEC, &within);
	}
	if (pmu_last[cpu].thread == th && pmu_last[cpu].c_switch == th->c_switch && now - pmu_last[cpu].at < within) {
		uint64_t tid = thread_tid(th);

		lck_spin_lock(&prof_lock);
		for (unsigned i = 0; i < PMU_THREADS; i++) {
			if (pmu_threads[i].tid == tid || pmu_threads[i].tid == 0) {
				pmu_threads[i].tid = tid;
				if (big) {
					pmu_threads[i].cycBig += cyc - pmu_last[cpu].cyc;
				} else {
					pmu_threads[i].cycSmall += cyc - pmu_last[cpu].cyc;
				}
				for (unsigned k = 0; k < 6; k++) {
					pmu_threads[i].ev[k] += (uint32_t)(ev[k] - pmu_last[cpu].ev[k]);   /* (32-bit counters) */
				}
				pmu_threads[i].kcycOf[cpu] += (uint32_t)((cyc - pmu_last[cpu].cyc) / 1000);
				pmu_threads[i].kinstOf[cpu] += (uint32_t)(ev[0] - pmu_last[cpu].ev[0]) / 1000;
				pmu_threads[i].samples++;
				break;
			}
		}
		lck_spin_unlock(&prof_lock);
	}
	pmu_last[cpu].thread = th;
	pmu_last[cpu].c_switch = th->c_switch;
	pmu_last[cpu].at = now;
	pmu_last[cpu].cyc = cyc;
	for (unsigned k = 0; k < 6; k++) {
		pmu_last[cpu].ev[k] = ev[k];
	}
}

static void
pmu_report(void)
{
	static const char *names[3][6] = {
		{ "inst", "L1D", "L2", "LLC", "stallBE", "stallFE" },
		{ "inst", "L1I", "dTLBwalk", "iTLBwalk", "brMiss", "L3" },
		{ "inst", "iTLB", "dTLB", "L2dTLB", "L2iTLB", "iTLBuse" },
	};
	const unsigned set = pmu_set == 2 || pmu_set == 3 ? pmu_set - 1 : 0;

	lck_spin_lock(&prof_lock);
	for (unsigned i = 0; i < PMU_THREADS && pmu_threads[i].tid != 0; i++) {
		const uint64_t cyc = pmu_threads[i].cycBig + pmu_threads[i].cycSmall, inst = pmu_threads[i].ev[0] ? pmu_threads[i].ev[0] : 1;

		if (cyc < 20000000) {                  /* (under ~10 ms of a big core: not worth a line) */
			continue;
		}
		/* per thousand instructions, and the stalls in tenths of a per cent of the cycles (set 1) */
		hakios_tl("dpmu: tid %llu: %llu Mcycles (%llu on small cores), %llu Minst, IPC %llu.%02llu; per 1000 inst %s %llu, %s %llu, %s %llu; "
		    "%s %llu, %s %llu%s (%llu samples)\n", pmu_threads[i].tid, cyc / 1000000, pmu_threads[i].cycSmall / 1000000,
		    pmu_threads[i].ev[0] / 1000000, inst * 100 / (cyc ? cyc : 1) / 100, inst * 100 / (cyc ? cyc : 1) % 100,
		    names[set][1], pmu_threads[i].ev[1] * 1000 / inst, names[set][2], pmu_threads[i].ev[2] * 1000 / inst,
		    names[set][3], pmu_threads[i].ev[3] * 1000 / inst,
		    names[set][4], set == 0 ? pmu_threads[i].ev[4] * 1000 / (cyc ? cyc : 1) : pmu_threads[i].ev[4] * 1000 / inst,
		    names[set][5], set == 0 ? pmu_threads[i].ev[5] * 1000 / (cyc ? cyc : 1) : pmu_threads[i].ev[5] * 1000 / inst,
		    set == 0 ? " (stalls per 1000 cycles)" : "", pmu_threads[i].samples);
#define ON(n)   pmu_threads[i].kcycOf[n] / 1000, pmu_threads[i].kinstOf[n] / 1000
		hakios_tl("dpmu: tid %llu by core, Mcycles/Minst: %u/%u %u/%u %u/%u %u/%u %u/%u %u/%u %u/%u %u/%u\n", pmu_threads[i].tid, ON(0),
		    ON(1), ON(2), ON(3), ON(4), ON(5), ON(6), ON(7));
#undef ON
	}
	bzero(pmu_threads, sizeof(pmu_threads));
	lck_spin_unlock(&prof_lock);
}

static void
prof_sample_cpu(void *arg __unused)
{
	thread_t th = current_thread();
	cpu_data_t *cd = getCpuDatap();
	const arm_saved_state_t *st;

	if (th == THREAD_NULL || get_threadtask(th) != prof_task || (st = (const arm_saved_state_t *)cd->cpu_int_state) == NULL ||
	    (prof_main_only && th != prof_main)) {
		return;
	}
	if (pmu_set != 0) {
		pmu_sample(th, cpu_number(), cd->cpu_cluster_type != CLUSTER_TYPE_E);
	}
	if (PSR64_IS_USER(get_saved_state_cpsr(st))) {
		prof_count(get_saved_state_pc(st) & 0x0000ffffffffffffull);   /* (the PAC bits off) */
		/* ... and who called the leaf it is in (its return address, LR): marked 2 */
		prof_count((get_saved_state_lr(st) & 0x0000fffffffffffcull) | 2);
		prof_user++;
		if (chain_pcs != NULL) {
			chain_count(st);
		}
	} else {
		prof_count(get_saved_state_pc(st) | 1);                         /* (odd: a kernel PC) */
		/* ... and its caller's return address, marked 3: a leaf's own PC (current_thread(), a lock's
		 * spin) says only that it is called often, not by whom */
		prof_count((get_saved_state_lr(st) & ~3ull) | 3);
		{
			const uint64_t base = th->kernel_stack, *frame = (const uint64_t *)get_saved_state_fp(st);

			for (unsigned up = 0; up < 2 && base != 0 && (uint64_t)frame >= base &&
			    (uint64_t)frame < base + kernel_stack_size - 16 && ((uint64_t)frame & 7) == 0; up++) {
				uint64_t pc = VM_KERNEL_STRIP_PTR(frame[1]);

				if (pc != 0) {
					prof_count((pc & ~3ull & ~(1ull << 60)) | 2 | up);
				}
				frame = (const uint64_t *)frame[0];
			}
		}
	}
	prof_samples++;
}

static void
prof_images(task_t task)
{
	struct user64_dyld_all_image_infos infos;
	vm_map_t map = get_task_map_reference(task);

	if (map == VM_MAP_NULL) {
		return;
	}
	if (task->all_image_info_addr != 0 &&
	    vm_map_read_user(map, task->all_image_info_addr, &infos, sizeof(infos)) == KERN_SUCCESS && infos.infoArray != 0) {
		hakios_tl("dprof: images %u, shared cache at %#llx slide %#llx, kernel slide %#lx\n", infos.infoArrayCount,
		    infos.sharedCacheBaseAddress, infos.sharedCacheSlide, (unsigned long)vm_kernel_slide);
		for (uint32_t i = 0; i < infos.infoArrayCount && i < 1024; i++) {
			struct user64_dyld_image_info img;
			char path[160];

			if (vm_map_read_user(map, infos.infoArray + i * sizeof(img), &img, sizeof(img)) != KERN_SUCCESS) {
				break;
			}
			if (infos.sharedCacheBaseAddress && img.imageLoadAddress >= infos.sharedCacheBaseAddress &&
			    img.imageLoadAddress < infos.sharedCacheBaseAddress + (8ULL << 30)) {
				continue;
			}
			bzero(path, sizeof(path));
			(void)vm_map_read_user(map, img.imageFilePath, path, sizeof(path) - 1);
			hakios_tl("dprof: image %#llx %s\n", img.imageLoadAddress, path);
		}
	}
	vm_map_deallocate(map);
}

static void
prof_report(void)
{
	static struct {
		uint64_t pc;
		uint32_t count;
	} top[PROF_LINES];
	uint64_t samples, user;
	boolean_t istate;

	bzero(top, sizeof(top));
	/*
	 * (prof_count() takes the lock in a cross-call's interrupt: one that reached this processor while
	 * this thread held it with interrupts on -- sent before the thread moved here -- would spin on it for
	 * good)
	 */
	istate = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&prof_lock);
	for (uint32_t k = 0; k < PROF_SLOTS; k++) {
		uint32_t c = prof_pcs[k].count;

		if (c == 0) {
			continue;
		}
		for (unsigned t = 0; t < PROF_LINES; t++) {
			if (c > top[t].count) {
				memmove(&top[t + 1], &top[t], (PROF_LINES - 1 - t) * sizeof(top[0]));
				top[t].pc = prof_pcs[k].pc;
				top[t].count = c;
				break;
			}
		}
	}
	bzero(prof_pcs, PROF_SLOTS * sizeof(prof_pcs[0]));
	samples = prof_samples;
	user = prof_user;
	prof_samples = prof_user = 0;
	lck_spin_unlock(&prof_lock);
	ml_set_interrupts_enabled(istate);
	hakios_tl("dprof: %s: %llu samples (%llu in user code), %llu lost\n", prof_name, samples, user, prof_lost);
	for (unsigned t = 0; t < PROF_LINES && top[t].count; t++) {
		const bool further = (top[t].pc >> 63) != 0 && (top[t].pc >> 60 & 1) == 0;

		hakios_tl("dprof: %c %#llx %u\n", further ? "de"[top[t].pc & 1] : "ulkc"[((top[t].pc & 1) << 1) | ((top[t].pc & 2) >> 1)],
		    (top[t].pc & ~3ull) | (further ? 1ull << 60 : 0), top[t].count);
	}
}

static task_t
prof_find(void)
{
	task_t found = TASK_NULL, task;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		void *p = get_bsdtask_info(task);

		if (p != NULL && strncmp(proc_name_address(p), prof_name, 16) == 0) {
			task_reference(task);
			found = task;
			task_lock(task);
			prof_main = queue_empty(&task->threads) ? THREAD_NULL : (thread_t)queue_first(&task->threads);
			task_unlock(task);
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return found;
}

static void
prof_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t secs = 10;

	PE_parse_boot_argn("hakios_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	PE_parse_boot_argn("hakios_pmu", &pmu_set, sizeof(pmu_set));
	PE_parse_boot_argn("hakios_prof_main", &prof_main_only, sizeof(prof_main_only));
	uint32_t chains = 0;
	if (PE_parse_boot_argn("hakios_prof_chains", &chains, sizeof(chains)) && chains != 0) {
		chain_pcs = kalloc_data(CHAIN_SLOTS * sizeof(chain_pcs[0]), Z_WAITOK | Z_ZERO);
	}
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		if (prof_task == TASK_NULL || !prof_task->active) {
			if (tick % 1000 == 0) {
				if (prof_task != TASK_NULL) {
					task_deallocate(prof_task);
				}
				prof_task = prof_find();
			}
			continue;
		}
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;

			if (cpu == cpu_number() || t == THREAD_NULL || get_threadtask(t) != prof_task) {
				continue;
			}
			(void)cpu_xcall(cpu, prof_sample_cpu, &prof_param);
		}
		if (tick % (secs * 1000ull) == 0) {
			prof_images(prof_task);
			prof_report();
			if (chain_pcs != NULL) {
				chain_report();
			}
			if (pmu_set != 0) {
				pmu_report();
			}
		}
	}
}

/*
 * hakios_prof=all: no PCs, only who is on each CPU, a thousand times a second -- the process each CPU's active thread
 * belongs to (the idle thread counted as "idle") -- and every hakios_prof_secs the processes that had the most of them:
 * which process keeps the cores busy, before asking what in it does.
 */
#define ALL_SLOTS       64

static void
prof_all_thread(__unused void *arg, __unused wait_result_t wr)
{
	static struct {
		char name[17];
		uint32_t count;
	} seen[ALL_SLOTS];
	uint32_t secs = 10, total = 0;

	PE_parse_boot_argn("hakios_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;
			const char *name = "?";
			char own[17];

			if (cpu == cpu_number() || t == THREAD_NULL) {
				continue;
			}
			if (cpu_to_processor(cpu) != PROCESSOR_NULL && t == cpu_to_processor(cpu)->idle_thread) {
				name = "idle";
			} else {
				task_t task = get_threadtask(t);
				void *p = task != TASK_NULL ? get_bsdtask_info(task) : NULL;

				if (task == kernel_task) {
					name = "kernel_task";
				} else if (p != NULL) {
					strlcpy(own, proc_name_address(p), sizeof(own));
					name = own;
				}
			}
			total++;
			for (unsigned i = 0; i < ALL_SLOTS; i++) {
				if (seen[i].count == 0 || strncmp(seen[i].name, name, 16) == 0) {
					if (seen[i].count == 0) {
						strlcpy(seen[i].name, name, sizeof(seen[i].name));
					}
					seen[i].count++;
					break;
				}
			}
		}
		if (tick % (secs * 1000ull) == 0 && total != 0) {
			char line[400];
			int at = 0;

			for (unsigned n = 0; n < 12; n++) {
				unsigned best = ALL_SLOTS;

				for (unsigned i = 0; i < ALL_SLOTS; i++) {
					if (seen[i].count != 0 && (best == ALL_SLOTS || seen[i].count > seen[best].count)) {
						best = i;
					}
				}
				if (best == ALL_SLOTS) {
					break;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s %u%%", seen[best].name,
				    seen[best].count * 100 / total);
				seen[best].count = 0;
			}
			hakios_tl("dprof: who is on the CPUs (%u samples):%s\n", total, line);
			bzero(seen, sizeof(seen));
			total = 0;
		}
	}
}

/*
 * Boot-arg hakios_waits=NAME: what that process's main thread waits for, each wait of WAITS_MS and more a line in the log
 * ("wt: AT us, MS ms: PC LR ...", the user stack it went to sleep with), and how long it could have run with every core
 * taken ("wr: AT us, MS ms"). A turn of 300 ms of SpringBoard's is work for half of it; this is the other half. Looked at
 * a thousand times a second, and asleep in between.
 */
#define WAITS_MS        4
#define WAITS_FRAMES    22
static char waits_name[17];

static void
waits_said(char kind, uint64_t from, uint64_t to, const uint64_t *stack, unsigned frames)
{
	char line[460];
	int at;
	uint64_t us, ms;

	absolutetime_to_nanoseconds(from, &us);
	absolutetime_to_nanoseconds(to - from, &ms);
	us /= NSEC_PER_USEC;
	ms /= NSEC_PER_MSEC;
	if (ms < (kind == 't' ? WAITS_MS : 2)) {
		return;
	}
	at = snprintf(line, sizeof(line), "w%c: %llu us, %llu ms:", kind, us, ms);
	for (unsigned i = 0; i < frames && at < (int)sizeof(line) - 16; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %llx", stack[i] & 0x0000ffffffffffffull);
	}
	hakios_tl("%s\n", line);
}

static unsigned
waits_stack(thread_t thread, uint64_t *stack)
{
	const arm_saved_state_t *state = get_user_regs(thread);
	vm_map_t map = get_task_map_reference(get_threadtask(thread));
	unsigned count = 0;

	if (map == VM_MAP_NULL) {
		return 0;
	}
	if (state != NULL && is_saved_state64(state)) {
		uint64_t frame[2], fp = get_saved_state_fp(state);

		stack[count++] = get_saved_state_pc(state);
		stack[count++] = get_saved_state_lr(state);
		while (count < WAITS_FRAMES && fp != 0 && (fp & 7) == 0 && vm_map_read_user(map, fp, frame, sizeof(frame)) == KERN_SUCCESS) {
			stack[count++] = frame[1];
			if (frame[0] <= fp) {
				break;
			}
			fp = frame[0];
		}
	}
	vm_map_deallocate(map);
	return count;
}

static void
waits_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t stack[WAITS_FRAMES], since = 0, ready_since = 0;
	uint32_t wait_switch = 0;
	unsigned frames = 0;

	for (uint64_t tick = 1;; tick++) {
		bool on = false;
		int state;

		delay_for_interval(1, NSEC_PER_MSEC);
		if (prof_task == TASK_NULL || !prof_task->active || prof_main == THREAD_NULL) {
			if (tick % 1000 == 0) {
				if (prof_task != TASK_NULL) {
					task_deallocate(prof_task);
				}
				since = ready_since = 0;
				prof_task = prof_find();
				if (prof_task != TASK_NULL) {
					prof_images(prof_task);
				}
			}
			continue;
		}
		state = prof_main->state;
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);

			on |= cd != NULL && cd->cpu_active_thread == prof_main;
		}
		if (since != 0 && (on || !(state & TH_WAIT) || prof_main->c_switch != wait_switch)) {
			waits_said('t', since, mach_absolute_time(), stack, frames);
			since = 0;
		}
		if (ready_since != 0 && (on || !(state & TH_RUN))) {
			waits_said('r', ready_since, mach_absolute_time(), NULL, 0);
			ready_since = 0;
		}
		if (!on && (state & TH_WAIT) && !(state & TH_RUN) && since == 0) {
			since = mach_absolute_time();
			wait_switch = prof_main->c_switch;
			frames = waits_stack(prof_main, stack);
		} else if (!on && (state & TH_RUN) && ready_since == 0) {
			ready_since = mach_absolute_time();
		}
	}
}

/*
 * Boot-arg fb_slow=MS (drivers/iokit/MiniIOMobileFramebuffer.cpp): where the window server's thread is at every
 * millisecond of a frame, said when the frame took longer: "sf: FRAME MS ms" and a line for each look -- "sf: +MS ms KIND
 * CPU: PC LR ...", KIND u in its own code, k in the kernel (the kernel's PC and its caller's first, then the stack it came
 * from), w asleep, r with no core to run on (these two: where in the kernel first).
 */
#define SLOW_LOOKS      160
#define SLOW_FRAMES     32
struct slow_look {
	uint64_t at;
	uint32_t frames;
	char kind, cpu;
	uint64_t stack[SLOW_FRAMES];
};
static struct slow_look *slow_looks;
static uint32_t slow_tried, slow_first, slow_ran;       /* looks begun; when the first did; how long the thread ran in it, us */
static uint32_t slow_none, slow_other, slow_answer, slow_answer_cpu;    /* looks without an answer; answered by another thread; the slowest, ns */
static uint64_t slow_ran_before;
extern uint64_t recount_current_thread_time_mach(void);         /* osfmk/kern/recount.h */
static thread_t slow_thread;                    /* the frame's being made, by this one; NULL: none is */
static task_t slow_task;
static uint64_t slow_since;
static uint32_t slow_count, slow_frame, slow_took;      /* (slow_took: to be said, and nothing looked at until it is) */
static int slow_asleep;
static uint64_t
slow_running(void)
{
	const boolean_t were = ml_set_interrupts_enabled(FALSE);
	const uint64_t ran = recount_current_thread_time_mach();        /* (which wants them off) */

	ml_set_interrupts_enabled(were);
	return ran;
}

void hakios_slow_begins(void);
void hakios_slow_ends(uint32_t frame, uint32_t slow_ms);

static void
slow_look_here(void *arg)
{
	struct slow_look *look = arg;
	const arm_saved_state_t *st = (const arm_saved_state_t *)getCpuDatap()->cpu_int_state;
	const thread_t th = current_thread();

	if (th != os_atomic_load(&slow_thread, relaxed) || st == NULL) {
		os_atomic_store(&look->kind, st == NULL ? 'n' : 'o', release);  /* (no state of its own; another thread by now) */
		return;
	}
	const char kind = PSR64_IS_USER(get_saved_state_cpsr(st)) ? 'u' : 'k';

	look->cpu = (char)('0' + cpu_number());
	if (kind == 'k') {
		look->stack[look->frames++] = get_saved_state_pc(st);
		look->stack[look->frames++] = VM_KERNEL_STRIP_PTR(get_saved_state_lr(st));
		st = get_user_regs(th);
	}
	if (st != NULL) {
		const pmap_t pmap = get_task_pmap(get_threadtask(th));
		uint64_t fp = get_saved_state_fp(st) & 0x0000ffffffffffffull;

		look->stack[look->frames++] = get_saved_state_pc(st);
		look->stack[look->frames++] = get_saved_state_lr(st) & 0x0000ffffffffffffull;
		while (look->frames < SLOW_FRAMES) {
			const uint64_t up = chain_word(pmap, fp) & 0x0000ffffffffffffull, pc = chain_word(pmap, fp + 8) & 0x0000ffffffffffffull;

			if (pc == 0) {
				break;
			}
			look->stack[look->frames++] = pc;
			if (up <= fp) {
				break;
			}
			fp = up;
		}
	}
	os_atomic_store(&look->kind, kind, release);
}

/* where in the kernel a thread that does not run went to sleep: up to SLOW_KERNEL frames, its own stack's */
#define SLOW_KERNEL     6
static unsigned
slow_kernel_stack(thread_t thread, uint64_t *stack)
{
	const vm_offset_t top = (vm_offset_t)VM_KERNEL_STRIP_PTR(thread->machine.kstackptr), low = thread->kernel_stack;
	struct arm_kernel_saved_state saved;
	unsigned count = 0;
	vm_offset_t fp;

	if (low == 0 || top == 0 || ml_nofault_copy(top, (vm_offset_t)&saved, sizeof(saved)) != sizeof(saved)) {
		stack[0] = (uint64_t)(uintptr_t)VM_KERNEL_STRIP_PTR(thread->continuation);
		return stack[0] != 0;
	}
	stack[count++] = (uint64_t)VM_KERNEL_STRIP_PTR(saved.lr);
	fp = (vm_offset_t)saved.fp;
	while (count < SLOW_KERNEL && fp >= low && fp < top && (fp & 7) == 0) {
		uint64_t frame[2];

		if (ml_nofault_copy(fp, (vm_offset_t)frame, sizeof(frame)) != sizeof(frame)) {
			break;
		}
		stack[count++] = (uint64_t)VM_KERNEL_STRIP_PTR(frame[1]);
		if (frame[0] <= fp) {
			break;
		}
		fp = (vm_offset_t)frame[0];
	}
	return count;
}

static void
slow_say(void)
{
	static uint32_t said;

	if (said++ % 64 == 0) {
		prof_images(slow_task);
	}
	hakios_tl("sf: %u %u ms, %u looks of %u tried, the first after %u us; it ran for %u us; %u not answered, %u by another; the "
	    "slowest answer %u us, core %u's\n", slow_frame, slow_took, slow_count, slow_tried, slow_first, slow_ran, slow_none, slow_other,
	    slow_answer / 1000, slow_answer_cpu);
	for (uint32_t i = 0; i < slow_count; i++) {
		const struct slow_look *look = &slow_looks[i];
		char line[250];                         /* (as long as the log takes one) */
		uint64_t ms;
		int at;

		absolutetime_to_nanoseconds(look->at - slow_since, &ms);
		at = snprintf(line, sizeof(line), "sf: +%llu ms %c %c:", ms / NSEC_PER_MSEC, look->kind, look->cpu);
		for (uint32_t f = 0; f < look->frames && at < (int)sizeof(line) - 20; f++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %llx", look->stack[f]);
		}
		hakios_tl("%s\n", line);
		if (i % 32 == 31) {
			delay_for_interval(2, NSEC_PER_MSEC);   /* (the log's reader) */
		}
	}
}

static void
slow_watch(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		thread_t thread;
		struct slow_look *look;
		uint64_t took;
		int state, on = -1;

		if (os_atomic_load(&slow_took, acquire) != 0) {
			slow_say();
			slow_count = 0;
			os_atomic_store(&slow_took, 0, release);
		}
		thread = os_atomic_load(&slow_thread, acquire);
		if (thread == THREAD_NULL) {
			assert_wait((event_t)&slow_thread, THREAD_UNINT);
			os_atomic_store(&slow_asleep, 1, seq_cst);
			if (os_atomic_load(&slow_thread, seq_cst) != THREAD_NULL || os_atomic_load(&slow_took, seq_cst) != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			thread_block(THREAD_CONTINUE_NULL);
			os_atomic_store(&slow_asleep, 0, relaxed);
			continue;
		}
		if (slow_count >= SLOW_LOOKS) {
			delay_for_interval(2, NSEC_PER_MSEC);
			continue;
		}
		look = &slow_looks[slow_count];
		look->at = mach_absolute_time();
		if (slow_tried++ == 0) {
			uint64_t ns;

			absolutetime_to_nanoseconds(look->at - slow_since, &ns);
			slow_first = (uint32_t)(ns / NSEC_PER_USEC);
		}
		look->frames = 0;
		look->kind = '?';
		look->cpu = '-';
		state = thread->state;
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);

			on = cd != NULL && cd->cpu_active_thread == thread ? cpu : on;
		}
		if (on >= 0 && on != cpu_number()) {
			(void)cpu_xcall(on, slow_look_here, look);      /* (which does not wait for it) */
			for (int us = 0; us < 2000 && os_atomic_load(&look->kind, acquire) == '?'; us += 5) {
				delay(5);
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - look->at, &took);
			if (took > slow_answer) {
				slow_answer = (uint32_t)took;
				slow_answer_cpu = (uint32_t)on;
			}
			slow_none += os_atomic_load(&look->kind, relaxed) == '?';
			slow_other += look->kind == 'o' || look->kind == 'n';
		} else if (on < 0) {
			look->kind = (state & TH_WAIT) && !(state & TH_RUN) ? 'w' : 'r';
			look->frames = slow_kernel_stack(thread, look->stack);
			look->frames += waits_stack(thread, look->stack + look->frames);
		}
		if (os_atomic_load(&slow_thread, acquire) == thread && look->kind != '?' && look->kind != 'o' && look->kind != 'n') {
			slow_count++;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
}

/* by the thread that makes the frame: it begins one, it hands it over */
void
hakios_slow_begins(void)
{
	thread_t thread;

	if (slow_looks == NULL) {
		static int started;

		if (os_atomic_xchg(&started, 1, relaxed) != 0) {
			return;
		}
		slow_looks = kalloc_data(SLOW_LOOKS * sizeof(slow_looks[0]), Z_WAITOK | Z_ZERO);
		if (slow_looks != NULL && kernel_thread_start_priority(slow_watch, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (os_atomic_load(&slow_took, acquire) != 0) {
		return;
	}
	slow_count = slow_tried = slow_first = slow_none = slow_other = slow_answer = 0;
	slow_ran_before = slow_running();
	slow_since = mach_absolute_time();
	slow_task = current_task();
	os_atomic_store(&slow_thread, current_thread(), seq_cst);
	if (os_atomic_load(&slow_asleep, seq_cst) != 0) {
		thread_wakeup((event_t)&slow_thread);
	}
}

void
hakios_slow_ends(uint32_t frame, uint32_t slow_ms)
{
	uint64_t ns, ran;

	if (os_atomic_load(&slow_thread, relaxed) != current_thread()) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - slow_since, &ns);
	os_atomic_store(&slow_thread, THREAD_NULL, seq_cst);
	/* (fb_slow=100 + MS: from one swap to the next, and not the pauses of a still picture) */
	if (ns >= slow_ms % 100 * NSEC_PER_MSEC && (slow_ms < 100 || ns < 40 * NSEC_PER_MSEC)) {
		slow_frame = frame;
		absolutetime_to_nanoseconds(slow_running() - slow_ran_before, &ran);
		slow_ran = (uint32_t)(ran / NSEC_PER_USEC);
		os_atomic_store(&slow_took, MAX((uint32_t)(ns / NSEC_PER_MSEC), 1u), release);
	}
}

void hakios_prof_start(void);

void
hakios_prof_start(void)
{
	thread_t thread;

	if (PE_parse_boot_arg_str("hakios_waits", waits_name, sizeof(waits_name)) && waits_name[0] != 0) {
		strlcpy(prof_name, waits_name, sizeof(prof_name));
		if (kernel_thread_start_priority(waits_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (!PE_parse_boot_arg_str("hakios_prof", prof_name, sizeof(prof_name)) || prof_name[0] == 0) {
		return;
	}
	if (strcmp(prof_name, "all") == 0) {
		if (kernel_thread_start_priority(prof_all_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	prof_pcs = kalloc_data(PROF_SLOTS * sizeof(prof_pcs[0]), Z_WAITOK | Z_ZERO);
	if (prof_pcs != NULL && kernel_thread_start_priority(prof_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * kern.hakios.knock=CORE (root, a test): is a processor there when another one wants it? For five seconds a thread bound to
 * it does nothing but look at the clock, with interrupts on, and notes each time it was away for longer than 300 us; and
 * from here it is signalled every millisecond, and how long its answer took is noted. Away and late together: something
 * below this kernel had it, or a handler. Late and never away: the signal did not arrive.
 */
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
extern processor_t thread_bind(processor_t processor);
static struct { int core; uint32_t stop, over, gaps, gap_most, ready; uint64_t answered; } knock;

static void
knock_spin(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t last, limit;

	(void)thread_bind(cpu_to_processor(knock.core));
	thread_block(THREAD_CONTINUE_NULL);
	nanoseconds_to_absolutetime(300 * NSEC_PER_USEC, &limit);
	last = mach_absolute_time();
	os_atomic_store(&knock.ready, 1, release);
	while (os_atomic_load(&knock.stop, acquire) == 0) {
		const uint64_t now = mach_absolute_time();

		if (now - last > limit) {
			uint64_t ns;

			absolutetime_to_nanoseconds(now - last, &ns);
			knock.gaps++;
			knock.gap_most = MAX(knock.gap_most, (uint32_t)(ns / NSEC_PER_USEC));
			hakios_tl("knock: core %d was away for %llu us, until %llu\n", knock.core, ns / NSEC_PER_USEC, now);
		}
		last = now;
	}
	(void)thread_bind(PROCESSOR_NULL);
	os_atomic_store(&knock.over, 1, release);
	thread_terminate(current_thread());
}

static void
knock_answer(void *arg)
{
	os_atomic_store((uint64_t *)arg, mach_absolute_time(), release);
}

static int
sysctl_knock SYSCTL_HANDLER_ARGS
{
	int core = -1, error = sysctl_handle_int(oidp, &core, 0, req);
	uint32_t late = 0, most = 0, asked = 0;
	thread_t thread;

	(void)arg1, (void)arg2;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!kauth_cred_issuser(kauth_cred_get()) || core < 0 || core > ml_get_max_cpu_number()) {
		return EINVAL;
	}
	bzero(&knock, sizeof(knock));
	knock.core = core;
	if (kernel_thread_start_priority(knock_spin, NULL, 60, &thread) != KERN_SUCCESS) {
		return ENOMEM;
	}
	thread_deallocate(thread);
	for (int i = 0; i < 2000 && os_atomic_load(&knock.ready, acquire) == 0; i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (int i = 0; i < 5000 && knock.ready != 0; i++) {
		uint64_t before, ns;

		delay_for_interval(1, NSEC_PER_MSEC);
		if (cpu_number() == core) {
			continue;
		}
		os_atomic_store(&knock.answered, 0, release);
		before = mach_absolute_time();
		(void)cpu_xcall(core, knock_answer, &knock.answered);
		for (int us = 0; us < 50000 && os_atomic_load(&knock.answered, acquire) == 0; us += 2) {
			delay(2);
		}
		asked++;
		absolutetime_to_nanoseconds((knock.answered != 0 ? knock.answered : mach_absolute_time()) - before, &ns);
		if (ns > 300 * NSEC_PER_USEC) {
			late++;
			most = MAX(most, (uint32_t)(ns / NSEC_PER_USEC));
			hakios_tl("knock: core %d answered after %llu us, at %llu, asked by core %d\n", core, ns / NSEC_PER_USEC, knock.answered, cpu_number());
		}
	}
	os_atomic_store(&knock.stop, 1, release);
	for (int i = 0; i < 2000 && os_atomic_load(&knock.over, acquire) == 0; i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	hakios_tl("knock: core %d: %u asked, %u answered late, the latest after %u us; away %u times, for %u us at most\n", core, asked, late,
	    most, knock.gaps, knock.gap_most);
	return 0;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, knock, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_knock, "I", "");
