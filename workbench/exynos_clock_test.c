/*
 * The Exynos 990's clocks (drivers/board/exynos_clock.c), run as it is against a model of the APM: its SRAM with the
 * channels and the table of speeds, and what it does when its interrupt is raised.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#ifndef __ARM_ARCH
#define __builtin_arm_dsb(x) __sync_synchronize()
#elif !defined(__clang__)
#define __builtin_arm_dsb(x) __sync_synchronize()
#endif
#include "board/exynos_clock.c"

void
hakios_exynos_rails_init(void)
{
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t beside[UNIT_BYTES / 4], power_warn, unit_reads;
static bool unit_dead;
static uint32_t apm[SRAM_BYTES / 4], khz_of[16], degrees[4], sets, wrong_first, cache_state[6];
static bool deaf, refuses, sensors_off;
static int battery = 25;
int hakios_battery_temperature(void) { return battery; }
static uint64_t drawn_us;
uint64_t hakios_mali_busy_us(void) { return drawn_us; }
static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static uint64_t first_cores, last_cores;
uint8_t cluster_id_to_pset_id[8] = { 5, 6 };
bool sched_cores_of_two_kinds;
uint32_t sched_pulled_to_big;
void sched_perfcontrol_edge_cpu_rotation_bitmasks_set(uint32_t pset, uint64_t preferred, uint64_t avoided)
{
	CHECK(pset == 6, "set %u", pset);
	first_cores = preferred;
	last_cores = avoided;
}

#define CHANNELS_AT     0x7100u
#define PLUGINS_AT      0x7600u
#define NAME_AT         0x7702u         /* (a name need not begin at a word) */
#define PLUGIN_AT       0x9000u
#define QUEUE(i)        (0x20000u + 0x1000u * (i))

static uint32_t table_at(uint32_t id) { return PLUGIN_AT + SPEEDS + SPEEDS_ENTRY * id; }

static void
speeds_put(uint32_t id, const uint32_t *khz, uint32_t count, uint32_t first)
{
	const uint32_t values = 0x400 + 0x100 * id;

	apm[table_at(id) / 4] = 2 | count << 8;
	apm[table_at(id) / 4 + 2] = first | 0xffff00;
	apm[table_at(id) / 4 + 5] = values | 0x1234u << 16;
	for (uint32_t i = 0; i < count; i++) {
		apm[(PLUGIN_AT + SPEEDS + values) / 4 + 2 * i] = khz[i];
		apm[(PLUGIN_AT + SPEEDS + values) / 4 + 2 * i + 1] = 700000;
	}
}

static void
apm_made(void)
{
	static const uint32_t ids[4] = { 2, CHANNEL_CLOCKS, CHANNEL_HEAT, CHANNEL_CACHE };
	static const uint32_t mif[] = { 2730000, 2028000, 1352000, 1014000, 676000, 421000 };
	static const uint32_t in[] = { 533000, 400000, 267000, 133000 };
	static const uint32_t small[] = { 2210000, 2002000, 1950000, 1742000, 1482000, 1248000, 1066000, 949000, 897000, 715000, 442000 };
	static const uint32_t middle[] = { 2600000, 2504000, 2106000, 1794000, 1508000, 1092000, 507000 };
	static const uint32_t big[] = { 3016000, 2730000, 2314000, 1924000, 1690000, 1222000, 546000 };
	static const uint32_t gpu[] = { 832000, 800000, 702000, 650000, 572000, 377000, 260000, 156000 };
	/* (as on the phone: the name before it is short, and ends right where this one begins) */
	const uint8_t names[] = "mfd\0plugin_DVFS_0_0_0.fw";

	apm[ABOUT / 4 + ABOUT_PLUGINS] = PLUGINS_AT;
	apm[ABOUT / 4 + ABOUT_PLUGIN_COUNT] = 2;
	apm[ABOUT / 4 + ABOUT_CHANNELS] = CHANNELS_AT;
	apm[ABOUT / 4 + ABOUT_CHANNEL_COUNT] = 4;
	apm[PLUGINS_AT / 4 + PLUGIN_WORDS + PLUGIN_BASE] = PLUGIN_AT | 1;
	apm[PLUGINS_AT / 4 + PLUGIN_WORDS + PLUGIN_NAME] = NAME_AT + 4;
	apm[PLUGINS_AT / 4 + PLUGIN_BASE] = 0x537d;
	apm[PLUGINS_AT / 4 + PLUGIN_NAME] = NAME_AT;
	memcpy((uint8_t *)apm + NAME_AT, names, sizeof(names));
	for (uint32_t i = 0; i < 4; i++) {
		uint32_t *c = &apm[CHANNELS_AT / 4 + CHANNEL_WORDS * i];

		c[0] = ids[i];
		c[4] = QUEUE(i);
		c[5] = QUEUE(i) + 4;
		c[6] = QUEUE(i) + 0x100;
		c[10] = QUEUE(i) + 8;
		c[11] = QUEUE(i) + 12;
		c[12] = QUEUE(i) + 0x800;
		c[CHANNEL_LENGTH] = 4;
		c[CHANNEL_MESSAGE] = 16;
	}
	speeds_put(SMALL, small, 11, 6);
	speeds_put(MIDDLE, middle, 7, 5);
	speeds_put(BIG, big, 7, 5);
	speeds_put(GPU, gpu, 8, 6);
	speeds_put(MEMORY, mif, 6, 3);
	speeds_put(BUS, in, 4, 1);
	khz_of[MEMORY] = 1014000;
	khz_of[BUS] = 400000;
	khz_of[SMALL] = 1066000;
	khz_of[MIDDLE] = 1092000;
	khz_of[BIG] = 1222000;
	khz_of[GPU] = 260000;
	degrees[0] = 41;
	degrees[1] = 40;
	degrees[2] = 39;
	degrees[3] = 38;
}

/* everything in a channel's queue answered, in turn */
static void
apm_works(uint32_t id)
{
	const uint32_t i = id == CHANNEL_POWER ? 0 : id == CHANNEL_CLOCKS ? 1 : id == CHANNEL_HEAT ? 2 : 3;
	uint32_t *q = &apm[QUEUE(i) / 4];

	CHECK(id == CHANNEL_POWER || id == CHANNEL_CLOCKS || id == CHANNEL_HEAT || id == CHANNEL_CACHE, "channel %u woken", id);
	while (q[0] != q[1]) {
		uint32_t m[4], *out;

		memcpy(m, &q[0x100 / 4 + 4 * q[0]], sizeof(m));
		q[0] = (q[0] + 1) % 4;
		if (deaf) {
			continue;
		}
		if (wrong_first != 0) {
			uint32_t *old = &q[0x800 / 4 + 4 * q[3]];       /* an answer that came too late for who asked */

			wrong_first--;
			old[0] = (m[0] & 0xffff) | 62u << 16;
			old[1] = 1;
			q[3] = (q[3] + 1) % 4;
		}
		CHECK((m[0] >> 16 & 0x3f) != 0 && m[0] >> 22 == 0, "a message without its number: %x", m[0]);
		if (id == CHANNEL_CLOCKS) {
			const uint32_t clock = m[0] & 0xffff;

			CHECK(clock == SMALL || clock == MIDDLE || clock == BIG || clock == GPU || clock == MEMORY || clock == BUS, "clock %u", clock);
			CHECK(m[2] == ASK_SET && m[3] == 0, "asked %u of %u", m[2], clock);
			if (refuses) {
				m[3] = 1;
			} else {
				CHECK(clock != BIG || m[1] <= 2002000, "a boost in a message");
				CHECK(clock != BIG || (beside[UNIT_STATE / 4] & 1) == 0, "both ways at once");
				khz_of[clock] = m[1];
				sets++;
				CHECK(khz_of[MEMORY] <= 2028000 || khz_of[BUS] == 533000, "the memory at %u with the bus at %u", khz_of[MEMORY], khz_of[BUS]);
			}
		} else if (id == CHANNEL_POWER) {
			CHECK((m[0] & 0xffff) == POWER_WARN, "the power chip's %x", m[0] & 0xffff);
			if ((m[1] & 0xff) == 1) {
				CHECK((m[1] >> 8 & 0xff) == 0x80, "%x", m[1]);
				power_warn = refuses ? power_warn : m[1] >> 8 & 0xff;
				m[1] = 1;
			} else {
				m[1] = power_warn << 8;
			}
		} else if (id == CHANNEL_CACHE) {
			const uint32_t what = m[0] & 0x3f;

			CHECK(what >= CACHE_FOR && what <= CACHE_KEEPS, "the cache asked %u", what);
			if (m[0] & CACHE_SET) {
				CHECK(what != CACHE_ON || cache_state[CACHE_FOR] == CACHE_FOR_PROCESSORS, "on for nobody");
				cache_state[what] = m[0] >> 6 & 0x3f;
			}
			m[1] = (m[0] & 0x103f) | cache_state[what] << 6;
		} else if ((m[1] & 0xff) == HEAT_READ) {
			m[1] = (m[1] & 0xffffff) | (sensors_off ? 0 : degrees[m[1] >> 16 & 3]) << 24;
		} else if ((m[1] & 0xff) == HEAT_ON) {
			sensors_off = false;
		}
		out = &q[0x800 / 4 + 4 * q[3]];
		memcpy(out, m, sizeof(m));
		q[3] = (q[3] + 1) % 4;
	}
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a >= UNIT && a < UNIT + UNIT_BYTES) {
		uint32_t *state = &beside[UNIT_STATE / 4];

		/* (it takes a while: the answer is there at the third look) */
		if (a == UNIT + UNIT_STATE && unit_reads != 0 && --unit_reads == 0) {
			const uint32_t entry = table_at(BIG) / 4, i = beside[UNIT_ASKED / 4] >> 8 & 0x3f;

			*state = (*state & ~(0x3fu << 24)) | i << 24 | UNIT_ANSWERED;
			khz_of[BIG] = apm[(PLUGIN_AT + SPEEDS + (apm[entry + 5] & 0xffff)) / 4 + 2 * i];
			CHECK(khz_of[BIG] <= 2002000 || khz_of[MEMORY] == 2730000 || beside[UNIT_ASKED / 4] >> 14 == 0, "%u with the memory at %u",
			    khz_of[BIG], khz_of[MEMORY]);
		}
		return beside[(a - UNIT) / 4];
	}
	CHECK(a >= SRAM && a < SRAM + SRAM_BYTES, "read of %lx", (unsigned long)a);
	return a >= SRAM && a < SRAM + SRAM_BYTES ? apm[(a - SRAM) / 4] : 0;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if (a >= UNIT && a < UNIT + UNIT_BYTES) {
		CHECK(power_warn == 0x80, "touched before the supply was watched");
		beside[(a - UNIT) / 4] = v;
		if (a == UNIT + UNIT_ASKED && (beside[UNIT_STATE / 4] & UNIT_ON) == UNIT_ON && !unit_dead) {
			CHECK((v & 0xff) == 0xff && (v >> 14 & 0x3f) == 1, "asked %x", v);
			unit_reads = 3;
		}
	} else if (a == MAILBOX + APM_INTERRUPT) {
		CHECK((v & 0xffff) == 0 && (v & (v - 1)) == 0, "interrupt %x", v);
		apm_works((uint32_t)__builtin_ctz(v) - 16);
	} else if (a == MAILBOX + ANSWERED) {
	} else {
		bool queue = false;

		for (uint32_t i = 0; i < 4; i++) {
			const uint32_t at = (uint32_t)(a - SRAM);

			queue |= at == QUEUE(i) + 4 || at == QUEUE(i) + 8 || (at >= QUEUE(i) + 0x100 && at < QUEUE(i) + 0x140);
		}
		CHECK(queue, "write to %lx", (unsigned long)a);
		if (queue) {
			apm[(a - SRAM) / 4] = v;
		}
	}
}

static void
ready(void)
{
	apm_made();
	sram = SRAM;
	mailbox = MAILBOX;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("asks\nnot_as_expected\nspeeds\nby_load\nby_heat\nbursts\nmemory_and_cache\nboost\nstill\n");
		return 0;
	}
	ready();
	if (strcmp(argv[1], "asks") == 0) {
		for (uint32_t i = 0; i < 200; i++) {    /* (round the queue and through every number) */
			CHECK(clock_set(BIG, 1222000 + i) && khz_of[BIG] == 1222000 + i, "%u: %u", i, khz_of[BIG]);
			CHECK(heat(2) == 39, "%u", heat(2));
		}
		wrong_first = 2;
		CHECK(heat(3) == 38, "another's answer taken");
		deaf = true;
		CHECK(!clock_set(GPU, 702000) && heat(0) == 0, "an answer from nobody");
		deaf = false;
		refuses = true;
		CHECK(!clock_set(GPU, 702000) && khz_of[GPU] == 260000, "refused, and taken for done");
		refuses = false;
		CHECK(clock_set(GPU, 702000) && khz_of[GPU] == 702000, "after that");
		sensors_off = true;
		CHECK(hottest() == 0, "off");
		sensors_off = false;
		CHECK(hottest() == 41, "%u", hottest());
	} else if (strcmp(argv[1], "not_as_expected") == 0) {
		apm[CHANNELS_AT / 4 + CHANNEL_WORDS + CHANNEL_MESSAGE] = 32;
		hakios_exynos_clock_init();
		CHECK(!governing && sets == 0, "messages of another size");
		apm_made();
		apm[CHANNELS_AT / 4 + CHANNEL_WORDS + 5] = SRAM_BYTES;
		hakios_exynos_clock_init();
		CHECK(!governing && sets == 0, "a queue outside");
		memset(apm, 0xff, sizeof(apm));
		hakios_exynos_clock_init();
		CHECK(!governing && sets == 0, "all ones");
		memset(apm, 0, sizeof(apm));
		hakios_exynos_clock_init();
		CHECK(!governing && sets == 0, "nothing");
	} else if (strcmp(argv[1], "speeds") == 0) {
		uint32_t table = speeds_table();

		CHECK(table == PLUGIN_AT + SPEEDS, "%x", table);
		speeds_of(&clocks[0], table, 100);
		CHECK(clocks[0].speeds == 8 && clocks[0].khz[0] == 897000 && clocks[0].khz[7] == 2002000, "%u: %u to %u", clocks[0].speeds,
		    clocks[0].khz[0], clocks[0].khz[clocks[0].speeds - 1]);
		CHECK(clocks[0].now == 1066000, "from the start %u", clocks[0].now);
		speeds_of(&clocks[2], table, 85);
		CHECK(clocks[2].khz[clocks[2].speeds - 1] == 1924000 && clocks[2].khz[0] == 546000, "%u", clocks[2].khz[clocks[2].speeds - 1]);
		speeds_of(&clocks[3], table, 100);
		CHECK(clocks[3].khz[clocks[3].speeds - 1] == 800000 && clocks[3].khz[0] == 156000, "%u", clocks[3].khz[clocks[3].speeds - 1]);
		apm[(PLUGIN_AT + SPEEDS + 0x400 + 0x100 * GPU) / 4 + 4] = 12;
		speeds_of(&clocks[3], table, 100);
		CHECK(clocks[3].speeds == 0, "not speeds");
	} else if (strcmp(argv[1], "by_load") == 0) {
		struct clock *c = &clocks[2];

		speeds_of(c, speeds_table(), 100);
		c->now = 1222000;
		clock_look(c, 100, false);
		CHECK(khz_of[BIG] == 1924000 && c->now == 1924000, "busy: %u", khz_of[BIG]);
		for (int i = 0; i < LOWER_LOOKS - 1; i++) {
			clock_look(c, i == 1 ? 60 : 5, false);
		}
		CHECK(khz_of[BIG] == 1924000, "down too soon: %u", khz_of[BIG]);
		clock_look(c, 5, false);
		CHECK(khz_of[BIG] == 1690000, "down to the most any look wanted: %u", khz_of[BIG]);
		for (int i = 0; i < 2 * LOWER_LOOKS; i++) {
			clock_look(c, 0, true);
		}
		CHECK(khz_of[BIG] == 1690000, "while it moves: %u", khz_of[BIG]);
		for (int i = 0; i < 2 * LOWER_LOOKS; i++) {
			clock_look(c, 0, false);
		}
		CHECK(khz_of[BIG] == 546000, "at rest: %u", khz_of[BIG]);
		deaf = true;
		clock_look(c, 100, false);
		CHECK(c->now == 546000, "believed to run at what was not taken");
	} else if (strcmp(argv[1], "memory_and_cache") == 0) {
		speeds_of(&memory, speeds_table(), 100);
		speeds_of(&bus, speeds_table(), 100);
		memory_calm = memory.now;
		bus_calm = bus.now;
		CHECK(memory_calm == 1014000 && bus_calm == 400000, "%u %u", memory_calm, bus_calm);
		memory_look(10, true);
		CHECK(khz_of[MEMORY] == 2730000 && khz_of[BUS] == 533000, "moving: %u %u", khz_of[MEMORY], khz_of[BUS]);
		for (int i = 0; i < MEMORY_STILL_LOOKS - 1; i++) {
			memory_look(10, false);
		}
		CHECK(khz_of[MEMORY] == 2730000, "down too soon");
		memory_look(10, false);
		CHECK(khz_of[MEMORY] == 1014000 && khz_of[BUS] == 400000, "at rest: %u %u", khz_of[MEMORY], khz_of[BUS]);
		memory_look(90, false);
		CHECK(khz_of[MEMORY] == 2730000, "a busy core: %u", khz_of[MEMORY]);
		limit = 70;
		memory_look(90, true);
		CHECK(khz_of[MEMORY] == 2730000, "warm: %u", khz_of[MEMORY]);
		limit = 40;
		memory_look(90, true);
		CHECK(khz_of[MEMORY] == 1014000 && khz_of[BUS] == 400000, "hot: %u %u", khz_of[MEMORY], khz_of[BUS]);
		{
			ml_topology_info_t cores = { .num_cpus = 7 };

			for (uint32_t i = 0; i < 7; i++) {
				cores.cpus[i].cluster_id = i < 2 || i == 3 || i == 5;
			}
			clocks[1].cores = 0x03;
			clocks[2].cores = 0x28;
			prefer_big(&cores);
			CHECK(first_cores == 0x28 && last_cores == 0x03, "%llx then %llx", (unsigned long long)first_cores, (unsigned long long)last_cores);
		}
		CHECK(cache_ask(CACHE_ON, false, 0) == 0, "off");
		CHECK(cache_ask(CACHE_FOR, true, CACHE_FOR_PROCESSORS) == CACHE_FOR_PROCESSORS && cache_ask(CACHE_ON, true, 1) == 1 &&
		    cache_state[CACHE_ON] == 1, "on: %u", cache_state[CACHE_ON]);
		deaf = true;
		CHECK(cache_ask(CACHE_ON, false, 0) == ~0u, "an answer from nobody");
	} else if (strcmp(argv[1], "boost") == 0) {
		static const uint32_t speeds[] = { 3016000, 2730000, 2314000, 2106000, 2002000, 1690000, 1222000, 546000 };
		struct clock *c = &clocks[2];

		speeds_put(BIG, speeds, 8, 6);
		speeds_at = speeds_table();
		speeds_of(&memory, speeds_at, 100);
		speeds_of(&bus, speeds_at, 100);
		memory_calm = memory.now;
		bus_calm = bus.now;
		speeds_of(c, speeds_at, 100);
		CHECK(c->khz[c->speeds - 1] == 2002000, "without it: %u", c->khz[c->speeds - 1]);
		refuses = true;
		boost_start(c);
		CHECK(!boost && beside[UNIT_STATE / 4] == 0, "with the supply not watched");
		refuses = false;
		unit_dead = true;
		boost_start(c);
		CHECK(!boost && (beside[UNIT_STATE / 4] & UNIT_ON) == 0, "with a unit that does not answer");
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2002000, "after that, by message: %u", khz_of[BIG]);
		unit_dead = false;
		c->now = 1222000;
		boost_start(c);
		speeds_of(c, speeds_at, 100);
		CHECK(boost && c->now == 1222000 && khz_of[BIG] == 1222000 && (beside[UNIT_STATE / 4] & UNIT_ON) == UNIT_ON, "%u", khz_of[BIG]);
		CHECK((beside[UNIT_OWN_BOOST / 4] & 3) == 2 && (beside[UNIT_OWN_BOOST / 4] >> 8 & 0x3f) == 4 && beside[UNIT_OWN_STEPS / 4] == 0x0ff00000 &&
		    beside[UNIT_OWN_STEPS / 4 + 1] == 0xaff00000, "%x %x %x", beside[UNIT_OWN_BOOST / 4], beside[UNIT_OWN_STEPS / 4], beside[UNIT_OWN_STEPS / 4 + 1]);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2002000, "with the memory slow: %u", khz_of[BIG]);
		memory_look(100, true);
		boost_look(c);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2730000 && c->now == 2730000 && beside[WATCH_LIMIT / 4] >> 24 == 8, "%u, %x", khz_of[BIG], beside[WATCH_LIMIT / 4]);
		beside[WATCH_STATE / 4] = WATCH_PULLED;
		boost_look(c);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2314000 && beside[WATCH_STATE / 4] == 0 && pulled == 1, "too much drawn: %u", khz_of[BIG]);
		for (int i = 0; i < BOOST_HELD_LOOKS; i++) {
			boost_look(c);
		}
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2730000, "and up again: %u", khz_of[BIG]);
		degrees[0] = 90;
		boost_look(c);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2002000, "hot: %u", khz_of[BIG]);
		degrees[0] = 82;
		boost_look(c);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2002000, "not cool yet: %u", khz_of[BIG]);
		degrees[0] = 70;
		boost_look(c);
		clock_look(c, 100, true);
		CHECK(khz_of[BIG] == 2730000, "cool: %u", khz_of[BIG]);
		limit = 40;
		memory_look(100, true);         /* (the model says so if the memory goes first) */
		CHECK(khz_of[BIG] == 2002000 && khz_of[MEMORY] == 1014000, "the memory made slow: %u %u", khz_of[BIG], khz_of[MEMORY]);
		limit = 100;
		memory_look(100, true);
		unit_dead = true;
		clock_look(c, 100, true);
		CHECK(!boost && khz_of[BIG] == 2002000 && c->now == 2002000, "the unit gone: %u", khz_of[BIG]);
	} else if (strcmp(argv[1], "bursts") == 0) {
		struct clock *c = &clocks[2];
		unsigned fast = 0;

		speeds_of(c, speeds_table(), 100);
		limit_by_heat(70, 44);
		burst_look(100, false, 10, 44);
		CHECK(allowed(c) == 60, "nothing moves: %u", allowed(c));
		burst_look(40, true, 10, 44);
		CHECK(allowed(c) == 60, "nothing busy: %u", allowed(c));
		for (int i = 0; i < 6000; i++) {
			burst_look(100, true, 10, 44);
			fast += allowed(c) == 100;
			CHECK(i != 100 || fast == 101, "the first second not at full speed: %u looks", fast);
		}
		CHECK(fast > 1400 && fast < 1600, "a minute of nothing but work: %u of 6000 looks at full speed", fast);
		for (int i = 0; i < 1000; i++) {
			burst_look(0, false, 10, 44);
		}
		limit_by_heat(95, 44);
		burst_look(100, true, 10, 44);
		CHECK(allowed(c) == 40, "a hot chip at %u %%", allowed(c));
		for (int i = 0; i < 40; i++) {
			limit_by_heat(60, 47);
		}
		burst_look(100, true, 10, 47);
		CHECK(allowed(c) == 40, "a hot battery at %u %%", allowed(c));
	} else if (strcmp(argv[1], "still") == 0) {
		uint64_t moved;

		/* the clock's second hand: ten pictures a second, and three of them are taken for a beginning */
		frame_alone = 30;
		while_moving = 300;
		framed_at = mach_absolute_time() - 1000;
		for (int i = 0; i < 10; i++) {
			for (int said = 0; said < 3; said++) {
				moved_at = 0;
				hakios_exynos_clock_frame(true);
				CHECK((moved_at != 0) == (i <= FRAMES_ALONE), "frame %d alone", i);
			}
			moved_at = 0;
			hakios_exynos_clock_frame(false);
			CHECK((moved_at != 0) == (i < FRAMES_ALONE), "frame %d alone, shown", i);
			framed_at -= 1000;
		}
		framed_at = mach_absolute_time();
		frame_alone = 1ull << 40;
		hakios_exynos_clock_frame(false);
		CHECK(moved_at != 0, "two near each other");
		frame_alone = 30;
		for (int i = 0; i < 10; i++) {
			framed_at -= 1000;
			hakios_exynos_clock_frame(false);
		}
		moved = moved_at = 0;
		hakios_exynos_clock_frame(true);
		CHECK(moved_at == moved, "begun, and alone for long");
		framed_at -= 1000;
		hakios_exynos_clock_hint();
		CHECK(moved_at != moved, "a touch");
		moved_at = 0;
		hakios_exynos_clock_frame(true);
		CHECK(moved_at != 0, "the first after a touch");
		/* nobody does anything with it: the large cores are held, the small ones, the GPU and the memory's table are not */
		calm = true;
		CHECK(allowed(&clocks[1]) == 60 && allowed(&clocks[2]) == 60 && allowed(&clocks[0]) == 100 && allowed(&clocks[3]) == 100, "calm: %u %u",
		    allowed(&clocks[1]), allowed(&clocks[2]));
		speeds_of(&clocks[1], speeds_table(), 100);
		clocks[1].now = 2600000;
		clock_look(&clocks[1], 100, false);
		CHECK(khz_of[MIDDLE] == 1508000, "busy, and calm: %u", khz_of[MIDDLE]);
		speeds_of(&clocks[3], speeds_table(), 100);
		clocks[3].now = 156000;
		clock_look(&clocks[3], 95, false);
		CHECK(khz_of[GPU] == 800000, "a GPU with no time over: %u", khz_of[GPU]);
		speeds_of(&memory, speeds_table(), 100);
		speeds_of(&bus, speeds_table(), 100);
		memory_calm = 1352000;
		memory_rest = 676000;
		bus_calm = bus.now;
		for (int i = 0; i < 100; i++) {
			memory_look(i % 5 == 0 ? 100 : 10, false);
			CHECK(khz_of[MEMORY] <= 1352000, "a busy core now and then: %u", khz_of[MEMORY]);
		}
		CHECK(khz_of[MEMORY] == 676000, "its rest: %u", khz_of[MEMORY]);
		for (int i = 0; i < 50; i++) {
			memory_look(100, false);
		}
		CHECK(khz_of[MEMORY] == 1352000, "work that goes on: %u", khz_of[MEMORY]);
		calm = false;
		memory_look(100, false);
		CHECK(khz_of[MEMORY] == 2730000, "work somebody may wait for: %u", khz_of[MEMORY]);
	} else {
		struct clock *c = &clocks[3];

		speeds_of(c, speeds_table(), 100);
		c->now = 260000;
		clock_look(c, 100, true);
		CHECK(khz_of[GPU] == 800000, "%u", khz_of[GPU]);
		limit_by_heat(82, 30);
		CHECK(limit == 100, "slower before the chip is hot: %u", limit);
		for (int i = 0; i < 4; i++) {
			limit_by_heat(86, 30);
		}
		CHECK(limit == 80, "%u", limit);
		clock_look(c, 100, true);
		CHECK(khz_of[GPU] == 800000, "the GPU gave way before the processors: %u", khz_of[GPU]);
		limit_by_heat(80, 43);
		CHECK(limit == 70, "a warm battery: %u", limit);
		for (int i = 0; i < 40; i++) {
			limit_by_heat(80, 41);
		}
		CHECK(limit == 80, "the chip's own, and the battery's is not a step a second: %u", limit);
		limit_by_heat(80, 50);
		CHECK(limit == 40, "a hot battery: %u", limit);
		limit_by_heat(95, 30);
		CHECK(limit == 40, "%u", limit);
		clock_look(c, 100, true);
		CHECK(khz_of[GPU] <= 560000, "still fast when hot: %u", khz_of[GPU]);
		for (int i = 0; i < 40; i++) {
			limit_by_heat(80, 30);
		}
		CHECK(limit == 40, "between the two it stays: %u", limit);
		for (int i = 0; i < 40; i++) {
			limit_by_heat(50, 30);
		}
		CHECK(limit == 100, "%u", limit);
		limit_by_heat(0, 30);
		CHECK(limit == 60, "it does not say: %u", limit);
	}
	fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
	return failures != 0;
}
