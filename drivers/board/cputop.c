/*
 * Boot-arg cputop=S: every S seconds, the processes that took the most CPU time since the last time, by name and pid,
 * and how many processes came and went meanwhile. (All cores at 98-100 % for the first minute and
 * more after boot -- the governor's own line says how busy each CPU is, not for whom.)
 *
 * A process's time is its task's (recount_task_times: every thread's, the ones that are gone too), taken from each live
 * process in turn (proc_iterate holds a reference to it meanwhile). A process that came and went between two looks is
 * not seen, only counted: what each process had at the last look is kept by pid.
 *
 * Then the threads of the kernel's own process and of the busiest other one, the same way: by name, or by number and
 * priority where nobody named one.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc_internal.h>
#include <sys/bsdtask_info.h>
#include <kern/recount.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

#define CPUTOP_PROCS            640
#define CPUTOP_SHOWN            12
#define CPUTOP_MAX_SECONDS      3600

extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern task_t proc_task(proc_t);

struct cputop_entry {
	int             pid;
	uint64_t        total;          /* user and system, absolute time */
	uint64_t        took;           /* since the last look */
	char            name[24];
};

static struct cputop_entry cputop_was[CPUTOP_PROCS], cputop_now[CPUTOP_PROCS];
static uint32_t cputop_was_count, cputop_now_count, cputop_new;
static uint32_t cputop_seconds;
extern struct { uint64_t waits, shorts, ticks, pad[5]; } hakios_waits_of[8];     /* osfmk/arm64/cpu.c: a core's waiting */
extern uint64_t hakios_tb_emulated_count(void);         /* machine_routines.c: a program's own reads of the timer, trapped */

static int
cputop_one(proc_t p, void *arg __unused)
{
	struct cputop_entry *e;
	struct recount_times_mach times;
	task_t task = proc_task(p);
	int pid = proc_pid(p);
	uint32_t i;

	if (task == TASK_NULL || cputop_now_count >= CPUTOP_PROCS) {
		return PROC_RETURNED;
	}
	times = recount_task_times(task);
	e = &cputop_now[cputop_now_count++];
	e->pid = pid;
	e->total = times.rtm_user + times.rtm_system;
	e->took = e->total;
	for (i = 0; i < cputop_was_count; i++) {
		if (cputop_was[i].pid == pid) {
			e->took = e->total >= cputop_was[i].total ? e->total - cputop_was[i].total : 0;
			break;
		}
	}
	if (i == cputop_was_count && cputop_was_count != 0) {
		cputop_new++;
	}
	strlcpy(e->name, proc_best_name(p), sizeof(e->name));
	return PROC_RETURNED;
}

#define CPUTOP_THREADS          512
#define CPUTOP_THREADS_SHOWN    10
static struct cputop_thread {
	uint64_t        id, total, took;        /* (nanoseconds) */
} threads_was[2][CPUTOP_THREADS], threads_now[CPUTOP_THREADS];
static uint64_t thread_ids[CPUTOP_THREADS];
static uint32_t threads_was_count[2];
static int threads_was_pid[2];

extern unsigned hakios_kernel_thread_where(uint64_t tid, uint64_t *at, unsigned most);   /* user_exception_trace.c */

/* the threads of process PID that took most since the last look at it (place 0: the kernel's, 1: another's) */
static void
cputop_threads(uint32_t place, int pid, const char *name)
{
	struct proc_threadinfo_internal info;
	proc_t p = pid == 0 ? kernproc : proc_find(pid);
	char line[640] = "";
	uint32_t count;
	int at = 0;

	if (p == PROC_NULL) {
		return;
	}
	if (threads_was_pid[place] != pid) {
		threads_was_pid[place] = pid;
		threads_was_count[place] = 0;
	}
	count = (uint32_t)fill_taskthreadlist(proc_task(p), thread_ids, CPUTOP_THREADS, true) / sizeof(thread_ids[0]);
	for (uint32_t i = 0; i < count; i++) {
		struct cputop_thread *t = &threads_now[i];

		*t = (struct cputop_thread){ .id = thread_ids[i] };
		if (fill_taskthreadinfo(proc_task(p), t->id, true, &info, NULL, NULL) == 0) {
			t->total = t->took = info.pth_user_time + info.pth_system_time;
		}
		for (uint32_t j = 0; j < threads_was_count[place]; j++) {
			if (threads_was[place][j].id == t->id) {
				t->took = t->total > threads_was[place][j].total ? t->total - threads_was[place][j].total : 0;
				break;
			}
		}
	}
	bcopy(threads_now, threads_was[place], sizeof(threads_now[0]) * count);
	threads_was_count[place] = count;
	for (uint32_t shown = 0; shown < CPUTOP_THREADS_SHOWN && at < (int)sizeof(line) - 1; shown++) {
		uint32_t best = 0;

		for (uint32_t i = 1; i < count; i++) {
			best = threads_now[i].took > threads_now[best].took ? i : best;
		}
		if (count == 0 || threads_now[best].took < NSEC_PER_MSEC) {
			break;
		}
		if (fill_taskthreadinfo(proc_task(p), threads_now[best].id, true, &info, NULL, NULL) == 0) {
			at += info.pth_name[0] != 0 ? snprintf(line + at, sizeof(line) - (size_t)at, " %s %llu", info.pth_name, threads_now[best].took / NSEC_PER_MSEC) :
			    snprintf(line + at, sizeof(line) - (size_t)at, " #%llu(pri %d) %llu", threads_now[best].id, info.pth_curpri, threads_now[best].took / NSEC_PER_MSEC);
		}
		if (place == 0 && info.pth_name[0] == 0 && threads_now[best].took > cputop_seconds * NSEC_PER_SEC / 20) {
			uint64_t where[12];
			const unsigned frames = hakios_kernel_thread_where(threads_now[best].id, where, 12);
			char stack[256] = "";

			for (unsigned i = 0, to = 0; i < frames && to < sizeof(stack) - 20; i++) {
				to += (unsigned)snprintf(stack + to, sizeof(stack) - to, " %llx", where[i]);
			}
			hakios_tl("cputop: #%llu was at%s\n", threads_now[best].id, stack);
		}
		threads_now[best].took = 0;
	}
	if (p != kernproc) {
		proc_rele(p);
	}
	hakios_tl("cputop: %s[%d]'s %u threads, ms:%s\n", name, pid, count, line);
}

static void
cputop_thread(void *arg __unused, wait_result_t w __unused)
{
	uint64_t reads, reads_was = 0, waits_was[8][3] = { { 0 } };

	for (;;) {
		uint64_t all = 0, ns;
		uint32_t gone = 0;
		char line[640] = "";            /* (said as it is when no process took any time: empty, not whatever was there) */
		int at = 0;

		delay_for_interval(cputop_seconds * 1000, NSEC_PER_MSEC);
		cputop_now_count = 0;
		cputop_new = 0;
		proc_iterate(PROC_ALLPROCLIST, cputop_one, NULL, NULL, NULL);
		for (uint32_t i = 0; i < cputop_was_count; i++) {
			uint32_t j;

			for (j = 0; j < cputop_now_count && cputop_now[j].pid != cputop_was[i].pid; j++) {
			}
			gone += j == cputop_now_count;
		}
		for (uint32_t i = 0; i < cputop_now_count; i++) {
			all += cputop_now[i].took;
		}
		/* the CPUTOP_SHOWN that took most, by selection: a few hundred processes */
		for (uint32_t shown = 0; shown < CPUTOP_SHOWN && shown < cputop_now_count; shown++) {
			uint32_t best = shown;

			for (uint32_t i = shown + 1; i < cputop_now_count; i++) {
				if (cputop_now[i].took > cputop_now[best].took) {
					best = i;
				}
			}
			if (best != shown) {
				struct cputop_entry t = cputop_now[shown];

				cputop_now[shown] = cputop_now[best];
				cputop_now[best] = t;
			}
			if (cputop_now[shown].took == 0) {
				break;
			}
			absolutetime_to_nanoseconds(cputop_now[shown].took, &ns);
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s[%d] %llu", cputop_now[shown].name,
			    cputop_now[shown].pid, ns / NSEC_PER_MSEC);
			if (at >= (int)sizeof(line) - 1) {
				break;
			}
		}
		absolutetime_to_nanoseconds(all, &ns);
		hakios_tl("cputop: %u s: %llu ms of CPU in %u processes (%u new, %u gone); most, ms:%s\n", cputop_seconds,
		    ns / NSEC_PER_MSEC, cputop_now_count, cputop_new, gone, line);
		at = 0;
		for (unsigned c = 0; c < 8; c++) {
			const uint64_t waits = hakios_waits_of[c].waits, shorts = hakios_waits_of[c].shorts, ticks = hakios_waits_of[c].ticks;

			if (waits != waits_was[c][0] && at < (int)sizeof(line) - 60) {
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %u: %llu (%llu short) %llu%%", c,
				    (waits - waits_was[c][0]) / cputop_seconds, (shorts - waits_was[c][1]) / cputop_seconds,
				    (ticks - waits_was[c][2]) / (260000ull * cputop_seconds));
			}
			waits_was[c][0] = waits;
			waits_was[c][1] = shorts;
			waits_was[c][2] = ticks;
		}
		hakios_tl("cputop: the cores' waits a second, and of the time:%s\n", line);
		reads = hakios_tb_emulated_count();
		if (reads != reads_was) {
			hakios_tl("cputop: programs read the clock %llu times a second\n", (reads - reads_was) / cputop_seconds);
			reads_was = reads;
		}
		cputop_threads(0, 0, "kernel");
		if (cputop_now_count > 1) {
			const struct cputop_entry *other = &cputop_now[cputop_now[0].pid == 0 ? 1 : 0];

			cputop_threads(1, other->pid, other->name);
		}
		bcopy(cputop_now, cputop_was, sizeof(cputop_now[0]) * cputop_now_count);
		cputop_was_count = cputop_now_count;
	}
}

void hakios_cputop_start(void);
void
hakios_cputop_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("cputop", &cputop_seconds, sizeof(cputop_seconds)) || cputop_seconds == 0) {
		return;
	}
	/* at most an hour: in milliseconds (the wait's unit) more than 49 days would not fit in 32 bits */
	cputop_seconds = cputop_seconds > CPUTOP_MAX_SECONDS ? CPUTOP_MAX_SECONDS : cputop_seconds;
	if (kernel_thread_start(cputop_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios cputop");
		thread_deallocate(thread);
	}
}
