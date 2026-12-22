/*
 * The clocks of an Exynos 990: its three groups of cores and its GPU, by their load, and lower while the chip or the
 * phone is hot (boot-arg clocks=0: left as S-Boot set them; clocks_max=PERCENT of the fastest there is, 85 by default).
 * And what stands between all of them and their work: the memory's clock with its bus's (clocks_memory=0: left as they
 * were), and the system cache before the memory (system_cache=0: likewise).
 *
 * The clocks and their voltages belong to a small processor of the SoC's own, the APM. It is asked through queues in its
 * SRAM -- a message of four words into a channel's queue, the queue's end moved on, a mailbox interrupt -- and answers in
 * the channel's other queue under the message's number. What a clock can run at, each speed with its voltage, stands in
 * the same SRAM, written by S-Boot from the chip's fuses. Layouts: Samsung's acpm_ipc.c, acpm_dvfs.c, fvmap.h,
 * exynos_acpm_tmu.h, exynos-sci.c.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/processor.h>
#include <kern/cpu_number.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern void sched_perfcontrol_edge_cpu_rotation_bitmasks_set(uint32_t pset_id, uint64_t preferred, uint64_t avoided);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);       /* osfmk/arm64/machine_routines.c (patches/0002) */
extern uint8_t cluster_id_to_pset_id[];                                 /* osfmk/kern/processor.h, for its own */

#define MAILBOX                 0x15900000ull
#define APM_INTERRUPT           0x08u                   /* (its channels' bits from 16 on) */
#define ANSWERED                0x20u                   /* (a channel's bit: its answer has been taken) */
#define SRAM                    0x02039000ull
#define SRAM_BYTES              0x38000u
#define ABOUT                   0x7000u                 /* what is where: words */
#define ABOUT_PLUGINS           0u
#define ABOUT_PLUGIN_COUNT      1u
#define ABOUT_CHANNELS          2u
#define ABOUT_CHANNEL_COUNT     6u
#define PLUGIN_WORDS            12u
#define PLUGIN_BASE             1u
#define PLUGIN_NAME             11u
#define CHANNEL_WORDS           18u                     /* its number first; then, from the APM's side: */
#define CHANNEL_IN_REAR         4u                      /* what it takes from: how far it has got, the end, the messages */
#define CHANNEL_OUT_REAR        10u                     /* what it answers into: how far we have got, the end, the messages */
#define CHANNEL_LENGTH          13u
#define CHANNEL_MESSAGE         14u                     /* a message's bytes */
#define SPEEDS                  0xbc00u                 /* the table of clocks, from the "dvfs" plug-in's base on */
#define SPEEDS_ENTRY            24u                     /* one clock's: how many speeds in its second byte, where they are at +20, */
#define SPEEDS_FIRST            8u                      /* ...and here, in the lowest byte, which of them S-Boot started it at */

#define CHANNEL_CLOCKS          0u
#define CHANNEL_HEAT            9u
#define CHANNEL_CACHE           10u
#define ASK_SET                 0u
#define CACHE_FOR               3u                      /* (what is asked: bits 0-5; the value, 6-11; 12: set; an error, 13-15) */
#define CACHE_ON                4u
#define CACHE_KEEPS             5u                      /* what it holds, while the cores sleep */
#define CACHE_SET               (1u << 12)
#define CACHE_FOR_PROCESSORS    2u                      /* all three groups', the way Samsung's phones run */
#define HEAT_INIT               0x01u
#define HEAT_READ               0x02u
#define HEAT_ON                 0x13u
#define NUMBER_SHIFT            16
#define ANSWER_US               2000

enum { MEMORY = 0, BUS = 1, SMALL = 2, MIDDLE = 3, BIG = 4, GPU = 10 };          /* the APM's numbers for them */

#define SPEEDS_MAX              40
#define GOVERNED                4

static struct clock {
	const char *name;
	uint32_t id, most_khz, floor_khz, load_floor_khz;       /* the most there is, never below, never below while the interface moves */
	uint32_t held_khz;                                      /* never above, whatever clocks_max says; 0: nothing to say */
	uint32_t cores;                                         /* the kernel's cores in it, by cpu number */
	uint32_t khz[SPEEDS_MAX], speeds;                       /* slowest first, none above the most allowed */
	uint32_t now, lower_looks, lower_most;
} clocks[GOVERNED] = {
	{ .name = "small", .id = SMALL, .most_khz = 2002000, .floor_khz = 800000, .load_floor_khz = 1000000 },
	{ .name = "middle", .id = MIDDLE, .most_khz = 2600000, .floor_khz = 500000, .load_floor_khz = 1500000 },
	/* (faster than this, Samsung has a unit beside these two watch their supply -- "hiu" -- which nobody sets up here) */
	{ .name = "big", .id = BIG, .most_khz = 2730000, .floor_khz = 500000, .load_floor_khz = 1600000, .held_khz = 2002000 },
	{ .name = "GPU", .id = GPU, .most_khz = 800000, .floor_khz = 150000, .load_floor_khz = 500000 },
};

/* the memory, and the bus to it: at two speeds, S-Boot's and the fastest */
static struct clock memory = { .name = "memory", .id = MEMORY, .most_khz = 2730000, .floor_khz = 400000 };
static struct clock bus = { .name = "bus", .id = BUS, .most_khz = 667000, .floor_khz = 100000 };
static uint32_t memory_calm, bus_calm, memory_still;

static vm_offset_t sram, mailbox;
static LCK_GRP_DECLARE(clock_group, "exynos_clock");
static LCK_MTX_DECLARE(asking, &clock_group);
static uint32_t number[16];
static uint32_t moving_floor;           /* clocks_moving=PERCENT: of a processor's fastest, never below while the interface moves; 0: load_floor_khz */
static uint32_t limit = 100;            /* percent of the most each clock may have, by the heat (allowed()) */
static uint32_t limit_chip = 100;       /* ... by the chip's own heat alone */
static bool burst;                      /* the battery's heat does not count just now (burst_look()) */
static bool governing;
static uint64_t moved_at;

static uint32_t
word(uint32_t at)
{
	return at + 4 <= SRAM_BYTES && (at & 3) == 0 ? rd(sram + at) : 0;
}

/* a channel's words in the SRAM, or 0: no such channel, or not laid out as this driver takes it to be */
static uint32_t
channel(uint32_t wanted)
{
	const uint32_t first = word(ABOUT + 4 * ABOUT_CHANNELS), count = word(ABOUT + 4 * ABOUT_CHANNEL_COUNT);

	for (uint32_t i = 0; i < count && i < 32; i++) {
		const uint32_t at = first + 4 * CHANNEL_WORDS * i, length = word(at + 4 * CHANNEL_LENGTH);

		if (word(at) != wanted) {
			continue;
		}
		for (uint32_t w = 0; w < 3; w++) {
			const uint32_t in = word(at + 4 * (CHANNEL_IN_REAR + w)), out = word(at + 4 * (CHANNEL_OUT_REAR + w));

			if (in == 0 || out == 0 || in >= SRAM_BYTES || out >= SRAM_BYTES || ((in | out) & 3) != 0) {
				return 0;
			}
		}
		return word(at + 4 * CHANNEL_MESSAGE) == 16 && length >= 2 && length <= 64 ? at : 0;
	}
	return 0;
}

/* MESSAGE to a channel and its answer in its place; false: no answer in time */
static bool
ask(uint32_t to, uint32_t message[4])
{
	const uint32_t at = channel(to);
	uint32_t length, in_rear, in_end, in, out_rear, out_end, out, end, n;
	bool answered = false;

	if (at == 0) {
		return false;
	}
	length = word(at + 4 * CHANNEL_LENGTH);
	in_rear = word(at + 4 * CHANNEL_IN_REAR);
	in_end = word(at + 4 * (CHANNEL_IN_REAR + 1));
	in = word(at + 4 * (CHANNEL_IN_REAR + 2));
	out_rear = word(at + 4 * CHANNEL_OUT_REAR);
	out_end = word(at + 4 * (CHANNEL_OUT_REAR + 1));
	out = word(at + 4 * (CHANNEL_OUT_REAR + 2));
	lck_mtx_lock(&asking);
	end = word(in_end);
	if (end >= length || (end + 1) % length == word(in_rear)) {
		lck_mtx_unlock(&asking);
		return false;                   /* (full: it does not take them) */
	}
	n = number[to] = number[to] % 63 + 1;
	message[0] = (message[0] & ~(0x3fu << NUMBER_SHIFT)) | n << NUMBER_SHIFT;
	for (uint32_t w = 0; w < 4; w++) {
		wr(sram + in + 16 * end + 4 * w, message[w]);
	}
	__builtin_arm_dsb(0xf);
	wr(sram + in_end, (end + 1) % length);
	__builtin_arm_dsb(0xf);
	wr(mailbox + APM_INTERRUPT, 1u << (to + 16));
	for (uint32_t waited = 0; waited < ANSWER_US && !answered; waited += 10) {
		uint32_t rear = word(out_rear);

		delay(10);
		while (rear < length && rear != word(out_end) && !answered) {
			const uint32_t from = out + 16 * rear;

			if ((word(from) >> NUMBER_SHIFT & 0x3f) == n) {
				for (uint32_t w = 0; w < 4; w++) {
					message[w] = word(from + 4 * w);
				}
				answered = true;
			}
			rear = (rear + 1) % length;     /* (one that is not ours is an answer nobody waited for any more) */
			wr(sram + out_rear, rear);
		}
	}
	wr(mailbox + ANSWERED, 1u << to);
	lck_mtx_unlock(&asking);
	return answered;
}

/* (There is a question for a clock's speed too, which this APM answers with 0 even after a speed was set.) */
static bool
clock_set(uint32_t id, uint32_t khz)
{
	uint32_t m[4] = { id, khz, ASK_SET, 0 };

	return ask(CHANNEL_CLOCKS, m) && m[3] == 0;
}

#ifndef HAKIOS_MMIO_TEST
/* the MHz of the core this runs on, by what it takes for 32000 additions that wait for each other: a cycle each */
static uint32_t
core_measured(uint32_t *cpu)
{
	const boolean_t were = ml_set_interrupts_enabled(FALSE);
	uint64_t x = 0, left = 1000, began = mach_absolute_time(), ns;

	__asm__ volatile ("1:\n .rept 32\n add %0, %0, #1\n .endr\n subs %1, %1, #1\n b.ne 1b" : "+r" (x), "+r" (left) : : "cc");
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	*cpu = (uint32_t)cpu_number();
	ml_set_interrupts_enabled(were);
	return (uint32_t)(32000ull * 1000 / (ns != 0 ? ns : 1));
}
#else
static uint32_t core_measured(uint32_t *cpu) { *cpu = 0; return 0; }
#endif

/* degrees at one of the chip's places (0 the big cores, 1 middle, 2 small, 3 GPU); 0: not said */
static uint32_t
heat(uint32_t place)
{
	uint32_t m[4] = { 0, HEAT_READ | place << 16, 0, 0 };

	return ask(CHANNEL_HEAT, m) && (m[1] >> 24) < 126 ? m[1] >> 24 : 0;
}

static uint32_t
hottest(void)
{
	uint32_t most = 0;

	for (uint32_t place = 0; place < 4; place++) {
		most = MAX(most, heat(place));
	}
	return most;
}

/* where the table of speeds is: past the plug-in that sets them */
static uint32_t
speeds_table(void)
{
	const uint32_t first = word(ABOUT + 4 * ABOUT_PLUGINS), count = word(ABOUT + 4 * ABOUT_PLUGIN_COUNT);

	for (uint32_t i = 0; i < count && i < 32; i++) {
		const uint32_t at = first + 4 * PLUGIN_WORDS * i, name = word(at + 4 * PLUGIN_NAME);
		uint32_t last = 0;

		for (uint32_t c = name; name != 0 && c < name + 24; c++) {
			const uint32_t letter = word(c & ~3u) >> 8 * (c & 3) & 0xff;

			if (letter == 0) {
				break;
			}
			last = last << 8 | letter | 0x20;       /* (small letters) */
			if (last == 0x64766673) {       /* "dvfs" */
				return (word(at + 4 * PLUGIN_BASE) & ~1u) + SPEEDS;
			}
		}
	}
	return 0;
}

static void
speeds_of(struct clock *c, uint32_t table, uint32_t percent)
{
	const uint32_t entry = table + SPEEDS_ENTRY * c->id, count = word(entry) >> 8 & 0xff, at = table + (word(entry + 20) & 0xffff);
	const uint32_t allowed = c->most_khz / 100 * percent, most = c->held_khz != 0 ? MIN(allowed, c->held_khz) : allowed;
	const uint32_t first = word(entry + SPEEDS_FIRST) & 0xff;

	c->speeds = 0;
	c->now = first < count ? word(at + 8 * first) : 0;
	for (uint32_t i = 0; i < count && i < SPEEDS_MAX; i++) {
		const uint32_t khz = word(at + 8 * i);
		uint32_t place = c->speeds;

		if (khz < 50000 || khz > 4000000) {
			c->speeds = 0;
			return;                 /* (no table of speeds, then) */
		}
		if (khz > most || khz < c->floor_khz) {
			continue;
		}
		for (; place > 0 && c->khz[place - 1] > khz; place--) {
			c->khz[place] = c->khz[place - 1];
		}
		c->khz[place] = khz;
		c->speeds++;
	}
}

/*
 * What the heat leaves a clock, in percent. The processors give way first: the GPU, which draws every frame of glass, keeps
 * all of its speed until they are at 70, and is 30 above them from there on. (Cut alike, a warm phone's GPU ran at 377 MHz
 * of 800 and a frame took it 16 ms, while the processors had time over.)
 */
static uint32_t
allowed(const struct clock *c)
{
	const uint32_t now = burst ? limit_chip : limit;

	return c->id == GPU ? MIN(now + 30, 100u) : now;
}

/*
 * A warm battery does not get warmer by a quarter of a second at full speed, and that is what an application's opening is:
 * the interface's thread busy, once, between two rests. So while the interface moves and a core has no time over, the
 * battery's heat is not counted for BURST_MOST_MS together; what was used comes back at a fifth of the time that passes. (The
 * chip's own heat counts always. A battery of 46 degrees and more has no bursts.)
 */
#define BURST_MOST_MS           1500
static uint32_t burst_left = BURST_MOST_MS * 5;         /* fifths of milliseconds */
static void
burst_look(uint32_t busiest, bool moving, uint32_t passed_ms, int battery)
{
	burst_left = burst ? burst_left - MIN(burst_left, 5 * passed_ms) : MIN(burst_left + passed_ms, BURST_MOST_MS * 5u);
	burst = moving && busiest >= 70 && battery < 46 && limit < limit_chip && burst_left > (burst ? 0 : 100u * 5);
}

/* the slowest speed that is at least KHZ, within what the heat leaves */
static uint32_t
speed_for(const struct clock *c, uint32_t khz)
{
	const uint32_t most = c->khz[c->speeds - 1] / 100 * allowed(c);
	uint32_t chosen = c->khz[0];

	for (uint32_t i = 1; i < c->speeds && chosen < khz && c->khz[i] <= most; i++) {
		chosen = c->khz[i];
	}
	return chosen;
}

/*
 * What a clock runs at next: for what its busiest core did in the last look, at the speed it had, a quarter to spare; up
 * at once, down after some looks that all wanted it.
 */
#define LOWER_LOOKS             5
static void
clock_look(struct clock *c, uint32_t busy, bool moving)
{
	uint32_t want = busy >= 85 ? c->khz[c->speeds - 1] : c->now / 80 * busy;

	want = speed_for(c, moving ? MAX(want, moving_floor != 0 && c->id != GPU ? c->khz[c->speeds - 1] / 100 * moving_floor :
	    c->load_floor_khz) : want);
	if (want < c->now && c->now <= c->khz[c->speeds - 1] / 100 * allowed(c)) {
		c->lower_most = MAX(c->lower_most, want);
		if (++c->lower_looks < LOWER_LOOKS) {
			return;
		}
		want = c->lower_most;
	}
	c->lower_looks = c->lower_most = 0;
	if (want != c->now && clock_set(c->id, want)) {
		c->now = want;
	}
}

/*
 * The memory waits for nobody: a processor that misses its caches runs no faster than it answers. As fast as the heat lets
 * it while the interface moves or a core is busy, as S-Boot had it after MEMORY_STILL_LOOKS of neither. The bus is raised
 * before it and lowered after it: the fastest memory is not to run with a slow bus (the ECT's "minlock").
 */
#define MEMORY_STILL_LOOKS      20
static void
memory_look(uint32_t busiest, bool moving)
{
	uint32_t want, most;
	bool fast;

	if (memory.speeds == 0 || bus.speeds == 0) {
		return;
	}
	most = speed_for(&memory, memory.khz[memory.speeds - 1]);
	fast = most > memory_calm && (moving || busiest >= 70);
	memory_still = fast ? 0 : memory_still + 1;
	if (!fast && most > memory_calm && memory_still < MEMORY_STILL_LOOKS) {
		return;
	}
	want = fast ? bus.khz[bus.speeds - 1] : bus_calm;
	if (want > bus.now && clock_set(BUS, want)) {
		bus.now = want;
	}
	want = fast ? most : memory_calm;
	if (want != memory.now && (!fast || bus.now == bus.khz[bus.speeds - 1]) && clock_set(MEMORY, want)) {
		memory.now = want;
	}
	if (!fast && memory.now == memory_calm && bus.now != bus_calm && clock_set(BUS, bus_calm)) {
		bus.now = bus_calm;
	}
}

/* The system cache asked, or told: its value; ~0: no answer, or not that. */
static uint32_t
cache_ask(uint32_t what, bool set, uint32_t value)
{
	uint32_t m[4] = { what | value << 6 | (set ? CACHE_SET : 0), 0, 0, 0 };

	return ask(CHANNEL_CACHE, m) && (m[1] >> 13 & 7) == 0 ? m[1] >> 6 & 0x3f : ~0u;
}

/*
 * Once a second. The chip is made for more than a hand is: from 83 degrees inside (where its maker's own kernel begins)
 * everything gets slower a step a second, and faster again under 77. The battery (what a hand feels) takes minutes to
 * change, so what it leaves is by where it is, not a step for every second it is there: all until 40 degrees, a tenth
 * less for each one more. A chip that does not say how hot it is runs at 60 %.
 */
static void
limit_by_heat(uint32_t chip, int battery)
{
	const uint32_t by_battery = battery <= 40 ? 100 : battery >= 46 ? 40 : 100 - 10 * (uint32_t)(battery - 40);

	if (chip == 0) {
		limit_chip = 60;
	} else if (chip >= 93) {
		limit_chip = 40;
	} else if (chip >= 83) {
		limit_chip = limit_chip > 45 ? limit_chip - 5 : 40;
	} else if (chip < 77 && limit_chip < 100) {
		limit_chip += 5;
	}
	limit = MIN(limit_chip, by_battery);
}

/*
 * The two big cores before the two middle ones, for all that is not for the small ones: a load all over 3 MB takes them
 * 18 ns, for they have that much cache, and the middle ones 50 to 110. (Opening an application is code and data not
 * touched for a while: SpringBoard's main thread waited for them half of its time, on a middle core -- the first with
 * nothing to do, by number.) Said to the scheduler as Apple's performance controller says it: the cores it looks at
 * first, and those a thread leaves when another has nothing to do. Boot-arg big_first=0: by number.
 */
static void
prefer_big(const ml_topology_info_t *topology)
{
	const uint32_t middle = clocks[1].cores, big = clocks[2].cores;
	uint32_t on = 1;

	PE_parse_boot_argn("big_first", &on, sizeof(on));
	if (on != 0 && big != 0 && middle != 0) {
		const uint32_t cluster = topology->cpus[__builtin_ctz(big)].cluster_id;

		if (cluster == topology->cpus[__builtin_ctz(middle)].cluster_id) {
			sched_perfcontrol_edge_cpu_rotation_bitmasks_set((uint32_t)cluster_id_to_pset_id[cluster], big, middle);
			hakios_say("clocks: work goes to the big cores first (%x, then %x)\n", big, middle);
		}
	}
}

#ifndef HAKIOS_MMIO_TEST
/*
 * Boot-arg clocks_measure=1 (a test): what a load takes whose address is what the one before it loaded, all over 256 KB,
 * 1, 3, 6 and 32 MB: the caches one after the other, then the memory.
 */
#define MEASURED_BYTES          (32u << 20)
extern processor_t thread_bind(processor_t processor);                  /* osfmk/kern/sched_prim.h, for its own */
static void
memory_measure(const char *when, uint32_t core)
{
	static const uint32_t over[] = { 256u << 10, 1u << 20, 3u << 20, 6u << 20, MEASURED_BYTES };
	static uint32_t *lines;
	uint32_t tenths[5], at = 0;

	if (lines == NULL && (lines = kalloc_data(MEASURED_BYTES, Z_WAITOK)) == NULL) {
		return;
	}
	(void)thread_bind(cpu_to_processor((int)core));
	thread_block(THREAD_CONTINUE_NULL);
	for (uint32_t o = 0; o < 5; o++) {
		/* (a round trip through a power of two of lines, so 3 MB is 2 of every 4 and 1 of every 4 beside them: as near) */
		const uint32_t count = over[o] / 64, whole = count & (count - 1) ? 1u << (32 - __builtin_clz(count)) : count;
		uint32_t before = 0, first = ~0u;
		uint64_t best = ~0ull;

		for (uint32_t i = 0, x = 0; i < whole; i++, x = (x * 0xece66du + 0x2b) & (whole - 1)) {
			if (x < count) {
				if (first == ~0u) {
					first = x;
				} else {
					lines[before * 16] = x;
				}
				before = x;
			}
		}
		lines[before * 16] = first;
		at = first;
		for (uint32_t t = 0; t < 6; t++) {
			const uint32_t loads = MIN(count, 16384u);
			const boolean_t were = ml_set_interrupts_enabled(FALSE);
			uint64_t began = mach_absolute_time(), ns;

			for (uint32_t i = 0; i < loads; i++) {
				at = ((volatile uint32_t *)lines)[at * 16];
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
			ml_set_interrupts_enabled(were);
			best = MIN(best, ns * 10 / loads);
		}
		tenths[o] = (uint32_t)best;
	}
	(void)thread_bind(PROCESSOR_NULL);
	hakios_say("clocks: %s, core %u: a load of 256 KB %u.%u ns, 1 MB %u.%u, 3 MB %u.%u, 6 MB %u.%u, 32 MB %u.%u\n", when, core, tenths[0] / 10,
	    tenths[0] % 10, tenths[1] / 10, tenths[1] % 10, tenths[2] / 10, tenths[2] % 10, tenths[3] / 10, tenths[3] % 10, tenths[4] / 10,
	    tenths[4] % 10);
}

static void
memory_measure_all(void)
{
	static const struct { const char *when; uint32_t small, memory, bus, cache; } as[] = {
		{ "small 1053, memory 1716, cache off", 1053000, 1716000, 400000, 0 }, { "small 1053, memory 2730, cache off", 1053000, 2730000, 533000, 0 },
		{ "small 1053, memory 2730, cache on", 1053000, 2730000, 533000, 1 }, { "small 1456, memory 2730, cache on", 1456000, 2730000, 533000, 1 },
		{ "small 2002, memory 2730, cache on", 2002000, 2730000, 533000, 1 }, { "small 2002, memory 2730, cache off", 2002000, 2730000, 533000, 0 },
	};

	for (uint32_t i = 1; i < 3; i++) {
		(void)clock_set(clocks[i].id, clocks[i].khz[clocks[i].speeds - 1]);
	}
	for (uint32_t i = 0; i < sizeof(as) / sizeof(as[0]); i++) {
		(void)clock_set(SMALL, as[i].small);
		(void)clock_set(BUS, as[i].bus);
		(void)clock_set(MEMORY, as[i].memory);
		(void)cache_ask(CACHE_FOR, true, CACHE_FOR_PROCESSORS);
		(void)cache_ask(CACHE_ON, true, as[i].cache);
		for (uint32_t group = 1; group < 3; group++) {
			if (clocks[group].cores != 0) {
				memory_measure(as[i].when, (uint32_t)__builtin_ctz(clocks[group].cores));
			}
		}
	}
	for (uint32_t i = 0; i < 3; i++) {
		(void)clock_set(clocks[i].id, clocks[i].now);
	}
	(void)clock_set(MEMORY, memory_calm);
	(void)clock_set(BUS, bus_calm);
}
#endif

/* The interface moves: a touch, a frame begun or shown (cpufreq.c's hakios_cpufreq_hint()). The first after a rest is seen
 * to at once: at the end of a calm look, up to LOOK_CALM_MS later, the first two pictures were late. */
static uint64_t while_moving;                           /* that long after the last hint it still moves */
void
hakios_exynos_clock_hint(void)
{
	const uint64_t now = mach_absolute_time(), was = os_atomic_xchg(&moved_at, now, relaxed);

	if (now - was > while_moving) {
		thread_wakeup((event_t)&moved_at);
	}
}

#define LOOK_MS                 10
#define LOOK_CALM_MS            40
static void
clock_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time(), heated = then, said = then, second, ten;
	uint32_t chip = hottest(), most_chip = chip;
	bool moving = false;

	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	nanoseconds_to_absolutetime(10 * NSEC_PER_SEC, &ten);
	nanoseconds_to_absolutetime(300 * NSEC_PER_MSEC, &while_moving);
	while (governing) {
		uint32_t busy_of[32] = { 0 }, busiest = 0;
		uint64_t now, passed, hint = os_atomic_load(&moved_at, relaxed);

		assert_wait_timeout((event_t)&moved_at, THREAD_UNINT, moving ? LOOK_MS : LOOK_CALM_MS, NSEC_PER_MSEC);
		if (!moving && os_atomic_load(&moved_at, relaxed) != hint) {
			clear_wait(current_thread(), THREAD_AWAKENED);  /* (a hint between the last look and the wait) */
		}
		thread_block(THREAD_CONTINUE_NULL);
		now = mach_absolute_time();
		for (uint32_t i = 0; i < 32 && i < MAX_CPUS; i++) {
			uint64_t idle = 0, was = idle_before[i];

			if (ml_cpu_idle_time((int)i, &idle) && now > then) {
				idle_before[i] = idle;
				busy_of[i] = now - then > idle - was ? (uint32_t)(100 * (now - then - (idle - was)) / (now - then)) : 0;
				busiest = MAX(busiest, busy_of[i]);
			}
		}
		absolutetime_to_nanoseconds(now - then, &passed);
		then = now;
		hint = os_atomic_load(&moved_at, relaxed);
		moving = hint != 0 && now - hint < while_moving;
		if (now - heated >= second) {
			heated = now;
			chip = hottest();
			most_chip = MAX(most_chip, chip);
			limit_by_heat(chip, hakios_battery_temperature());
		}
		burst_look(busiest, moving, (uint32_t)(passed / NSEC_PER_MSEC), hakios_battery_temperature());
		for (uint32_t i = 0; i < GOVERNED && governing; i++) {
			struct clock *c = &clocks[i];
			uint32_t busy = 0;

			if (c->speeds == 0) {
				continue;
			}
			for (uint32_t cpu = 0; cpu < 32; cpu++) {
				busy = c->cores >> cpu & 1 ? MAX(busy, busy_of[cpu]) : busy;
			}
			/* (the GPU: as fast as it may while something is drawn, its slowest when nothing is) */
			clock_look(c, c->id == GPU ? (moving ? 100 : 0) : busy, moving);
		}
		memory_look(busiest, moving);
		if (now - said >= ten) {
			uint32_t cpu, measured = core_measured(&cpu);

			said = now;
			hakios_say("clocks: small %u, middle %u, big %u, GPU %u, memory %u MHz (core %u measured: %u); %u degrees, %u at most since the "
			    "last line, battery %d; %u %% allowed, %u ms of full speed left\n", clocks[0].now / 1000, clocks[1].now / 1000, clocks[2].now / 1000, clocks[3].now / 1000,
			    memory.now / 1000, cpu, measured, chip, most_chip, hakios_battery_temperature(), limit, burst_left / 5);
			most_chip = chip;
		}
	}
}

/* Before the way back to the loader: the governor stops where it is. (No message is sent from there: nothing may wait.) */
void
hakios_exynos_clock_quiesce(void)
{
	governing = false;
}

void
hakios_exynos_clock_init(void)
{
	const struct hakios_board *board = hakios_board();
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t on = 1, percent = 85, with_memory = 1, with_cache = 1, table, m[4] = { 0, HEAT_INIT, 0, 0 };
	thread_t thread;

	if (board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return;
	}
	PE_parse_boot_argn("clocks", &on, sizeof(on));
	PE_parse_boot_argn("clocks_max", &percent, sizeof(percent));
	PE_parse_boot_argn("clocks_moving", &moving_floor, sizeof(moving_floor));
	moving_floor = MIN(moving_floor, 100u);
	PE_parse_boot_argn("clocks_memory", &with_memory, sizeof(with_memory));
	PE_parse_boot_argn("system_cache", &with_cache, sizeof(with_cache));
	percent = MAX(MIN(percent, 100u), 30u);
	sram = ml_io_map(SRAM, SRAM_BYTES);
	mailbox = ml_io_map(MAILBOX, 0x1000);
	table = speeds_table();
	if (channel(CHANNEL_CLOCKS) == 0 || table == 0) {
		hakios_say("clocks: the APM's SRAM is not laid out as expected (%x %x, %u channels, speeds at %x): left alone\n",
		    word(ABOUT), word(ABOUT + 8), word(ABOUT + 4 * ABOUT_CHANNEL_COUNT), table);
		for (uint32_t i = 0; i < 32 && i < word(ABOUT + 4 * ABOUT_CHANNEL_COUNT); i++) {
			const uint32_t at = word(ABOUT + 4 * ABOUT_CHANNELS) + 4 * CHANNEL_WORDS * i;

			hakios_say("clocks: channel %u, type %u: in %x %x %x, out %x %x %x, %u of %u bytes, %x\n", word(at), word(at + 12), word(at + 16),
			    word(at + 20), word(at + 24), word(at + 40), word(at + 44), word(at + 48), word(at + 52), word(at + 56), word(at + 68));
		}
		return;
	}
	for (uint32_t i = 0; i < topology->num_cpus && i < 32; i++) {
		const uint32_t core = topology->cpus[i].phys_id;

		clocks[core & 0x100 ? 2 : (core & 7) >= 4 ? 1 : 0].cores |= 1u << i;
	}
	prefer_big(topology);
	/* (S-Boot measures too, and may have left the sensors on: only those that say nothing are started) */
	if (hottest() == 0) {
		(void)ask(CHANNEL_HEAT, m);
		for (uint32_t place = 0; place < 4 && hottest() == 0; place++) {
			uint32_t start[4] = { 0, HEAT_ON | place << 16, 1, 0 };

			(void)ask(CHANNEL_HEAT, start);
		}
		sleep_ms(20);
		hakios_say("clocks: the heat sensors were off, started\n");
	}
	hakios_say("clocks: %u %u %u %u degrees\n", heat(0), heat(1), heat(2), heat(3));
	for (uint32_t i = 0; i < GOVERNED; i++) {
		struct clock *c = &clocks[i];

		speeds_of(c, table, percent);
		hakios_say("clocks: %s: %u MHz from the start, %u speeds from %u to %u\n", c->name, c->now / 1000, c->speeds,
		    c->speeds ? c->khz[0] / 1000 : 0, c->speeds ? c->khz[c->speeds - 1] / 1000 : 0);
	}
	for (uint32_t i = 0; i < 2; i++) {
		struct clock *c = i == 0 ? &memory : &bus;

		speeds_of(c, table, 100);
		hakios_say("clocks: %s: %u MHz from the start, %u speeds from %u to %u\n", c->name, c->now / 1000, c->speeds,
		    c->speeds ? c->khz[0] / 1000 : 0, c->speeds ? c->khz[c->speeds - 1] / 1000 : 0);
	}
	memory_calm = memory.now;
	bus_calm = bus.now;
	hakios_say("clocks: the system cache: %s, for %d\n", cache_ask(CACHE_ON, false, 0) == 1 ? "on" : "off", (int)cache_ask(CACHE_FOR, false, 0));
	if (on == 0) {
		return;
	}
#ifndef HAKIOS_MMIO_TEST
	{
		uint32_t measure = 0;

		if (PE_parse_boot_argn("clocks_measure", &measure, sizeof(measure)) && measure != 0) {
			memory_measure_all();
		}
	}
#endif
	if (with_cache != 0) {
		(void)cache_ask(CACHE_KEEPS, true, 1);
		(void)cache_ask(CACHE_FOR, true, CACHE_FOR_PROCESSORS);
		hakios_say("clocks: the system cache %s\n", cache_ask(CACHE_ON, true, 1) != ~0u ? "switched on" : "does not answer");
	}
	if (with_memory == 0 || memory_calm == 0 || bus_calm == 0) {
		memory.speeds = 0;
	}
	governing = true;
	if (kernel_thread_start(clock_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios clock");
		thread_deallocate(thread);
	}
}
