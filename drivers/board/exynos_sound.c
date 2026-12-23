/*
 * The speakers of an Exynos 990 Galaxy: what Darwin plays (/dev/hakios-audio, board/audio.c) to its two amplifiers.
 *
 *   Darwin's samples -> a ring -> the speakers' guard (board/guard.c) -> memory the sound block reads -> DMA 3, the
 *   matrix, the serial bus 2 -> two CS35L41 (board/cs35l41.h), the earpiece's speaker and the one at the bottom
 *
 * The block (board/exynos_abox.h) is given its power, its clocks and the matrix' words once, at the start, and its own
 * processor stays off. After that nothing runs while nothing plays: with the first sample that is not silence the DMA and
 * the bus are started, the amplifiers powered up on the bus's clock, and three seconds after the last one all of it is
 * stopped again. A DMA that stands still, an amplifier that reports a fault or does not answer: everything off, the
 * amplifiers through their reset, and the next sound tries again; after four in a row no more until the run ends.
 *
 * The matrix' words are what Samsung's own system had in them while it played on such a phone, read and first used by the
 * iOS 16 port of these phones, as is the order of all this (redwood_exynos_sound.c, APSL-2.0: NOTICE.md).
 *
 *   sound=1         on
 *   sound_below=N   the loudest there is, in eighths of a dB under the most the amplifiers have (109)
 *   sound_gain=N    eighths of a dB before the guard (48: Darwin leaves room for the iPhone's own speakers' tuning)
 *   sound_tone=MS   1 kHz for that long as it starts: to hear, or to have the microphone hear, that the way is open
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/audio.h>
#include <sys/systm.h>

#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#define I2C_GPIO_OWN_PINS
#define I2C_GPIO_HALF_US        2
#include "exynos_pins.h"
#include "cs35l41.h"
#include "exynos_abox.h"
#include "exynos_power.h"

extern void HakiosHapticsReady(void);             /* iokit/Kernel/BoardHaptics.cpp: the service their server waits for */

#define POWER_AUD               0x1900u         /* the block's power, in the PMU */
#define POWER_AUD_ACCESS        0x18e10204u
#define PMU_ALIVE               0x15860000ull
#define PMU_AUD_PADS            0x1920u         /* its pins let go of what they were held at */
#define PADS_LET_GO             (1u << 11)

#define CLOCKS                  0x18c00000ull
#define PLL_LOCK_TIME           0x000u
#define PLL_USED                0x100u          /* bit 4: the PLL, not the oscillator */
#define PLL_RATE                0x10cu          /* on (31), locked (29), M (25-16), P (13-8), S (2-0) */
#define PLL_FRACTION            0x114u
#define PLL_HZ                  1179648000ull   /* 48000 * 24576 */
#define OSCILLATOR_HZ           26000000ull
#define DIVIDE_SAMPLES          0x1800u         /* 16: 73.728 MHz, what the serial buses' clocks are made of */
#define DIVIDE_BLOCK            0x1804u         /* 6: 196.6 MHz */
#define DIVIDE_REGISTERS        0x1808u         /* 3 */
#define DIVIDE_MATRIX           0x1828u
#define CHOOSE_BUS_2            0x1014u
#define DIVIDE_BUS_2            0x1834u         /* 12: 6.144 MHz, 48 kHz of four slots of 32 bits */

#define ABOX                    0x18c50000ull
#define ABOX_MMU                0x18e50000ull   /* its own translation of addresses: off, the DMAs see memory as it is */
#define MMU_CONTROL             0x0u
#define MMU_CONTROL_OWN         0x8000u
#define ABOX_MEMORY_ASKED       0x10u
#define ABOX_MEMORY_THERE       0x14u

#define SPEAKERS_DMA            ABOX_DMA_OUT(3)
#define SPEAKERS_BUS            2
#define DMA_FRAMES              8192u           /* 171 ms; four bytes each */
#define DMA_BYTES               (DMA_FRAMES * HAKIOS_AUDIO_FRAME)
#define DMA_PIECE_BYTES         4096u
#define AMPLIFIERS_MA           4100            /* the most each's converter may take: the phone's device tree */

#define FEED_MS                 5
#define FEED_LEAST              720u            /* less than this (15 ms) ahead of the DMA with nothing to play: silence, up to */
#define FEED_KEEP               1440u           /* ... this */
#define FEED_MOST               5760u           /* 120 ms: no further ahead, what is more waits in the ring */
#define PIECE_FRAMES            960u            /* the most the guard takes at once is 1024 */
#define QUIET_US                3000000ull
#define SILENT                  32              /* a sample no louder than this (-60 dB) is no sound */
#define RING_FRAMES             16384u          /* 341 ms; a power of two */
#define TRIES                   4

static vm_offset_t clocks_at, abox, pmu, buffer;
static uint32_t buffer_physical;
static volatile bool running, leaving;

static LCK_GRP_DECLARE(sound_group, "exynos_sound");
static LCK_MTX_DECLARE(gpp4_lock, &sound_group);        /* gpp4: the amplifiers' lines, and others' pins */
static struct i2c_gpio l41_bus = { .scl = EXYNOS_PIN(PINS_PERIC0, 0x80, 2), .sda = EXYNOS_PIN(PINS_PERIC0, 0x80, 3) };
static struct cs35l41 amplifiers[2] = {
	{ .name = "top speaker's amplifier", .address = 0x41, .reset = EXYNOS_PIN(PINS_PERIC1, 0x120, 4), .slot = 0 },
	{ .name = "bottom speaker's amplifier", .address = 0x40, .reset = EXYNOS_PIN(PINS_PERIC1, 0x120, 5), .slot = 1 },
};
#define EACH(a)                 struct cs35l41 *a = amplifiers; a < &amplifiers[2]; a++

static int16_t ring[RING_FRAMES * 2];
static uint32_t ring_in, ring_out;              /* frames in and out of it since the start: the writer's, and the feeder's */
static uint32_t wanted;                         /* there is something to play */
static uint64_t heard_at;                       /* when a sample last was more than silence */
static uint32_t most_below = 109, gain = 6 * 8, tone_ms;
static uint32_t dry, late;                      /* times there was nothing to play in the middle of it; the DMA had caught up */

/* ---- the block ------------------------------------------------------------------------------------------------ */

vm_offset_t
hakios_exynos_abox_memory(uint32_t at, uint32_t size, uint32_t *physical)
{
	uint64_t low = 0;

	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0 || low + at + size > 1ull << 32) {
		return 0;
	}
	*physical = (uint32_t)low + at;
	return ml_io_map_wcomb((vm_offset_t)low + at, size);
}

bool
hakios_exynos_abox(vm_offset_t *registers, vm_offset_t *clocks)
{
	*registers = abox;
	*clocks = clocks_at;
	return __atomic_load_n(&running, __ATOMIC_ACQUIRE);
}

void
hakios_exynos_gpp4(unsigned pin, bool high)
{
	lck_mtx_lock(&gpp4_lock);
	exynos_pin_drive(EXYNOS_PIN(PINS_PERIC0, 0x80, pin), high);
	lck_mtx_unlock(&gpp4_lock);
}

/* What S-Boot plays its own sounds with is left as it is if it makes the rate, whatever it makes it from. */
static bool
pll(void)
{
	const uint32_t rate = rd(clocks_at + PLL_RATE), p = rate >> 8 & 0x3f, s = rate & 7;
	const uint64_t m = (uint64_t)(rate >> 16 & 0x3ff) << 16 | (rd(clocks_at + PLL_FRACTION) & 0xffff);
	const uint64_t hz = p == 0 ? 0 : OSCILLATOR_HZ * m / ((uint64_t)p << (16 + s));

	if ((rate >> 29 & 1) == 0 || hz < PLL_HZ - PLL_HZ / 10000 || hz > PLL_HZ + PLL_HZ / 10000) {
		clock_set(clocks_at + PLL_USED, 1u << 4, 0);
		wr(clocks_at + PLL_RATE, rate & ~(1u << 31));
		wr(clocks_at + PLL_LOCK_TIME, 4 * 500);
		wr(clocks_at + PLL_FRACTION, (rd(clocks_at + PLL_FRACTION) & ~0xffffu) | 31740);
		wr(clocks_at + PLL_RATE, (rate & ~(0x3ffu << 16 | 0x3fu << 8 | 7u)) | 1u << 31 | 181u << 16 | 4u << 8 | 1u << 4);
		for (unsigned waited = 0; (rd(clocks_at + PLL_RATE) >> 29 & 1) == 0; waited += 10) {
			if (waited >= 10000) {
				hakios_say("sound: the clock's PLL does not lock (%#x)\n", rd(clocks_at + PLL_RATE));
				return false;
			}
			spin_us(10);
		}
	}
	clock_set(clocks_at + PLL_USED, 1u << 4, 1u << 4);
	return true;
}

static bool
block_up(void)
{
	/* the block's own, the bridges to it, and the serial bus 2's: opened by hand, for nobody here asks for them */
	static const uint16_t gates[] = { 0x2010, 0x2018, 0x2028, 0x2048, 0x2058, 0x205c, 0x2070, 0x2074, 0x2078, 0x2094, 0x20a0 };
	static const uint16_t requests[] = { 0x301c, 0x3028, 0x3044, 0x3048 };

	if (!hakios_exynos_part_on(POWER_AUD, POWER_AUD_ACCESS)) {
		hakios_say("sound: the sound block does not come under power\n");
		return false;
	}
	wr(pmu + PMU_AUD_PADS, rd(pmu + PMU_AUD_PADS) | PADS_LET_GO);
	if (!pll()) {
		return false;
	}
	clock_set(clocks_at + DIVIDE_BLOCK, 0x7, 5);
	clock_set(clocks_at + DIVIDE_REGISTERS, 0x3, 2);
	clock_set(clocks_at + DIVIDE_SAMPLES, 0x1ff, 15);
	clock_set(clocks_at + DIVIDE_MATRIX, 0x1ff, 0);
	for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
		clock_gate(clocks_at + gates[i]);
	}
	for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
		clock_request(clocks_at + requests[i]);
	}
	clock_set(clocks_at + CHOOSE_BUS_2, 0x3, 0);
	clock_set(clocks_at + DIVIDE_BUS_2, 0x1ff, 11);
	return true;
}

/*
 * DMA 3, through the matrix' converter 7 into its mixer, and out over the serial bus 2: four slots of 32 bits, of which
 * the amplifiers take the first two. (Bits 0 to 2 of the translation's control all say it is on; S-Boot leaves bit 2.)
 */
static void
block_route(void)
{
	static const struct { uint16_t at; uint32_t value; } matrix[] = {
		{ 0x0038, 0x00000010 }, { 0x0044, 0x00000140 },
		{ 0x0200, 0x03020202 }, { 0x0204, 0x0000001b }, { 0x0208, 0x00000000 }, { 0x020c, 0x00000000 }, { 0x0210, 0x72100000 },
		{ 0x0214, 0xffff3654 }, { 0x0218, 0x02020202 }, { 0x021c, 0x02000202 }, { 0x0220, 0x02000000 }, { 0x0224, 0x02000200 },
		{ 0x0228, 0x02000400 }, { 0x022c, 0x00800600 }, { 0x0230, 0x02000800 }, { 0x0234, 0x02000a00 }, { 0x0238, 0x02000c00 },
		{ 0x023c, 0x02000e00 }, { 0x0240, 0x02001000 }, { 0x0244, 0x02001200 }, { 0x0248, 0x02001400 }, { 0x024c, 0x02001600 },
		{ 0x0250, 0x02c01800 }, { 0x0254, 0x01a01ac0 }, { 0x0258, 0x01a01c60 }, { 0x025c, 0x01101e00 }, { 0x0260, 0x02c02000 },
		{ 0x0264, 0x01a022c0 }, { 0x0268, 0x01a02460 }, { 0x026c, 0x01102600 }, { 0x0280, 0x00802800 }, { 0x0284, 0x02002a00 },
		{ 0x0288, 0x00000000 }, { 0x028c, 0x00000000 }, { 0x0290, 0x00000000 }, { 0x0294, 0x00000000 }, { 0x0298, 0x00000000 },
		{ 0x029c, 0x00000000 }, { 0x02a0, 0x00010008 }, { 0x02b0, 0x20010101 }, { 0x02b4, 0x01010101 }, { 0x02b8, 0x01010101 },
		{ 0x2710, 0x00010000 }, { 0x2714, 0x00000ccc }, { 0x2718, 0x00010000 }, { 0x271c, 0x00000ccc }, { 0x2700, 0x9bb000fc },
	};
	static const struct { uint16_t at; uint32_t value; } dma[] = {
		{ DMA_CONTROL, 9u << 8 | 4u << 19 },    /* two channels of 16 bits */
		{ DMA_VOLUME, 0x800000 }, { DMA_VOLUME_STEP, 0x10000 }, { DMA_BITS, 0x3 }, { DMA_PIECE, DMA_PIECE_BYTES },
	};
	const vm_offset_t mmu = ml_io_map(ABOX_MMU, 0x9000), bus = abox + ABOX_BUS(SPEAKERS_BUS);

	if ((rd(mmu + MMU_CONTROL) & 7) != 0 || (rd(mmu + MMU_CONTROL_OWN) & 1) != 0) {
		wr(mmu + MMU_CONTROL_OWN, 0);
		wr(mmu + MMU_CONTROL, 0);
	}
	wr(abox + ABOX_MEMORY_ASKED, 1);
	for (unsigned waited = 0; (rd(abox + ABOX_MEMORY_THERE) & 1) == 0 && waited < 10000; waited += 10) {
		spin_us(10);
	}
	wr(abox + SPEAKERS_DMA + DMA_CONTROL, rd(abox + SPEAKERS_DMA + DMA_CONTROL) & ~DMA_ON);
	wr(bus + BUS_CONTROL, rd(bus + BUS_CONTROL) & ~BUS_OUT);
	for (unsigned i = 0; i < sizeof(matrix) / sizeof(matrix[0]); i++) {
		wr(abox + matrix[i].at, matrix[i].value);
	}
	wr(abox + ABOX_BUSES_FROM, (rd(abox + ABOX_BUSES_FROM) & ~(0xfu << 4 * SPEAKERS_BUS)) | 1u << 4 * SPEAKERS_BUS);
	wr(bus + BUS_FORMAT, 0x1bcdf7df);
	for (unsigned i = 0; i < sizeof(dma) / sizeof(dma[0]); i++) {
		wr(abox + SPEAKERS_DMA + dma[i].at, dma[i].value);
	}
	wr(abox + SPEAKERS_DMA + DMA_BEGIN, buffer_physical);
	wr(abox + SPEAKERS_DMA + DMA_END, buffer_physical + DMA_BYTES);
	wr(abox + SPEAKERS_DMA + DMA_FROM, buffer_physical);
	for (unsigned pin = 0; pin < 4; pin++) {
		exynos_pin_set_field(EXYNOS_PIN(PINS_PERIC1, 0x100, pin), BANK_PULL, 0);
		exynos_pin_function(EXYNOS_PIN(PINS_PERIC1, 0x100, pin), 2);
	}
}

static void
stream(bool on)
{
	const vm_offset_t bus = abox + ABOX_BUS(SPEAKERS_BUS) + BUS_CONTROL, dma = abox + SPEAKERS_DMA + DMA_CONTROL;

	if (on) {
		abox_memory_write(buffer, NULL, DMA_BYTES);
		wr(bus, rd(bus) | BUS_MAKES_CLOCK | BUS_OUT);
		wr(dma, rd(dma) | DMA_ON);
	} else {
		wr(dma, rd(dma) & ~DMA_ON);
		wr(bus, rd(bus) & ~BUS_OUT);
	}
}

/* ---- the amplifiers ------------------------------------------------------------------------------------------- */

/*
 * Both through their reset and set up again: how many of them answer as they should. Their 1.8 V is a supply of the
 * second power chip that is not always found on.
 */
static unsigned
amplifiers_ready(void)
{
	uint32_t supply;
	unsigned ready = 0;

	if (!hakios_exynos_power_read(EXYNOS_POWER_SUB_LDO4, &supply)) {
		hakios_say("sound: the second power chip does not say how the amplifiers' supply is\n");
	} else if ((supply & EXYNOS_POWER_LDO_ON) != EXYNOS_POWER_LDO_ON) {
		(void)hakios_exynos_power_write(EXYNOS_POWER_SUB_LDO4, supply | EXYNOS_POWER_LDO_ON);
		sleep_ms(5);
	}
	for (EACH(a)) {
		exynos_pin_drive(a->reset, false);
	}
	sleep_ms(2);
	for (EACH(a)) {
		exynos_pin_drive(a->reset, true);
	}
	sleep_ms(3);
	lck_mtx_lock(&gpp4_lock);
	for (EACH(a)) {
		ready += l41_prepare(a, AMPLIFIERS_MA);
	}
	lck_mtx_unlock(&gpp4_lock);
	return ready;
}

static bool
amplifiers_up(void)
{
	bool up = true;

	lck_mtx_lock(&gpp4_lock);
	for (EACH(a)) {
		up = up && l41_up(a);
	}
	lck_mtx_unlock(&gpp4_lock);
	return up;
}

static void
amplifiers_down(void)
{
	lck_mtx_lock(&gpp4_lock);
	for (EACH(a)) {
		l41_down(a);
	}
	lck_mtx_unlock(&gpp4_lock);
	hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
}

/* As loud as Darwin says; and what they have to say themselves. */
static bool
amplifiers_look(bool faults)
{
	uint32_t below = 0, generation, wrong = 0;
	bool muted = false;

	(void)hakios_audio_volume(&below, &muted, &generation);
	below = muted ? L41_LEAST : most_below + below;
	lck_mtx_lock(&gpp4_lock);
	for (EACH(a)) {
		l41_level(a, below);
		wrong |= faults ? l41_faults(a) : 0;
	}
	lck_mtx_unlock(&gpp4_lock);
	hakios_guard_attenuation(below);
	if (wrong != 0) {
		hakios_say("sound: AN AMPLIFIER REPORTS A FAULT: %#x\n", wrong);
	}
	return wrong == 0;
}

/* ---- Darwin's samples ----------------------------------------------------------------------------------------- */

/* From the writer's thread, board/audio.c's lock held: it never waits. */
static uint32_t
take(const int16_t *frames, uint32_t count)
{
	const uint32_t in = ring_in, room = RING_FRAMES - (in - __atomic_load_n(&ring_out, __ATOMIC_ACQUIRE));
	const uint32_t taken = count < room ? count : room;
	bool sound = false;

	for (uint32_t i = 0; i < 2 * count && !sound; i++) {
		sound = frames[i] > SILENT || frames[i] < -SILENT;
	}
	if (!sound && __atomic_load_n(&wanted, __ATOMIC_ACQUIRE) == 0) {
		return count;                   /* (silence, and all is off: it may stay so) */
	}
	for (uint32_t i = 0; i < taken; i++) {
		ring[2 * ((in + i) % RING_FRAMES)] = frames[2 * i];
		ring[2 * ((in + i) % RING_FRAMES) + 1] = frames[2 * i + 1];
	}
	__atomic_store_n(&ring_in, in + taken, __ATOMIC_RELEASE);
	if (sound) {
		__atomic_store_n(&heard_at, now_us(), __ATOMIC_RELEASE);
		if (__atomic_exchange_n(&wanted, 1, __ATOMIC_ACQ_REL) == 0) {
			thread_wakeup((event_t)&wanted);
		}
	}
	return taken;
}

static bool
quiet(void)
{
	return now_us() - __atomic_load_n(&heard_at, __ATOMIC_ACQUIRE) >= QUIET_US;
}

/* COUNT frames from the ring, or with none to take silence, through the guard to where the DMA will read them: frame AT */
static void
give(uint64_t at, uint32_t count, bool silence)
{
	static _Alignas(4) int16_t piece[2 * PIECE_FRAMES];

	if (silence) {
		bzero(piece, count * HAKIOS_AUDIO_FRAME);
	} else {
		for (uint32_t i = 0; i < count; i++) {
			piece[2 * i] = ring[2 * ((ring_out + i) % RING_FRAMES)];
			piece[2 * i + 1] = ring[2 * ((ring_out + i) % RING_FRAMES) + 1];
		}
		__atomic_store_n(&ring_out, ring_out + count, __ATOMIC_RELEASE);
	}
	hakios_guard_process(piece, count);
	if (!silence && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(piece, count);
	}
	abox_memory_write(buffer + at % DMA_FRAMES * HAKIOS_AUDIO_FRAME, (const uint32_t *)(const void *)piece, count * HAKIOS_AUDIO_FRAME);
}

/* What there is to play, up to FEED_MOST ahead of the DMA at frame READ. Returns how far it is written. */
static uint64_t
feed(uint64_t written, uint64_t read)
{
	for (;;) {
		const uint32_t ahead = (uint32_t)(written - read), to_end = DMA_FRAMES - (uint32_t)(written % DMA_FRAMES);
		uint32_t count = __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE) - ring_out;
		const bool silence = count == 0;

		if (silence) {
			if (ahead >= FEED_LEAST) {
				break;
			}
			dry++;
			count = FEED_KEEP - ahead;
		} else if (ahead >= FEED_MOST) {
			break;
		} else {
			count = MIN(count, FEED_MOST - ahead);
		}
		count = MIN(MIN(count, PIECE_FRAMES), to_end);
		give(written, count, silence);
		written += count;
	}
	hakios_barrier();
	return written;
}

static void
tone(void)
{
	static const int16_t wave[48] = { 0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249, 3277, 3249, 3165, 3028,
		                          2838, 2600, 2317, 1995, 1638, 1254, 848, 428, 0, -428, -848, -1254, -1638, -1995, -2317,
		                          -2600, -2838, -3028, -3165, -3249, -3277, -3249, -3165, -3028, -2838, -2600, -2317,
		                          -1995, -1638, -1254, -848, -428 };
	int16_t two[2 * 48];

	for (unsigned i = 0; i < 48; i++) {
		two[2 * i] = two[2 * i + 1] = wave[i];
	}
	while (tone_ms != 0 && RING_FRAMES - (ring_in - ring_out) >= RING_FRAMES / 2) {
		(void)take(two, 48);
		tone_ms--;
	}
}

/* ---- the feeder's thread -------------------------------------------------------------------------------------- */

/* What the DMA has read is silence from then on: should nobody come in time, it goes over that and not over old sound. */
static void
forget(uint64_t from, uint64_t to)
{
	while (from < to) {
		const uint32_t at = (uint32_t)(from % DMA_FRAMES), count = MIN((uint32_t)(to - from), DMA_FRAMES - at);

		abox_memory_write(buffer + at * HAKIOS_AUDIO_FRAME, NULL, count * HAKIOS_AUDIO_FRAME);
		from += count;
	}
}

/* From the first sound to three seconds after the last. False: something did not go as it should. */
static bool
play(void)
{
	const vm_offset_t dma = abox + SPEAKERS_DMA;
	uint64_t read, written, moved = now_us(), looked = 0, faults_looked = moved;
	const uint64_t began = moved;
	uint32_t last, was_dry = dry, was_late = late, longest = 0;
	bool ok = true;

	stream(true);
	if (!amplifiers_up()) {
		amplifiers_down();
		stream(false);
		return false;
	}
	/* (only where in its ring the DMA is counts, not how often it has been around: from here on that is watched) */
	read = last = abox_dma_at(dma, DMA_PIECE_BYTES, DMA_BYTES) / HAKIOS_AUDIO_FRAME;
	written = read + FEED_KEEP;
	while (!leaving) {
		const uint32_t at = abox_dma_at(dma, DMA_PIECE_BYTES, DMA_BYTES) / HAKIOS_AUDIO_FRAME;
		const uint64_t now = now_us();

		const uint32_t passed = (at + DMA_FRAMES - last) % DMA_FRAMES;

		forget(read, read + passed);
		read += passed;
		longest = MAX(longest, passed);
		if (at != last) {
			last = at;
			moved = now;
		} else if (now - moved > 200000) {
			hakios_say("sound: THE DMA STANDS STILL at %u (%#x)\n", at, rd(dma + DMA_STATE));
			ok = false;
			break;
		}
		if (now - looked >= 50000) {
			const bool faults = now - faults_looked >= 500000;

			looked = now;
			faults_looked = faults ? now : faults_looked;
			if (!amplifiers_look(faults)) {
				ok = false;
				break;
			}
		}
		tone();
		if (written < read) {
			late++;
			written = read + FEED_LEAST;
		}
		written = feed(written, read);
		if (quiet()) {
			__atomic_store_n(&wanted, 0, __ATOMIC_RELEASE);
			if (quiet()) {
				break;
			}
			__atomic_store_n(&wanted, 1, __ATOMIC_RELEASE);         /* (it came just then) */
		}
		sleep_ms(FEED_MS);
	}
	amplifiers_down();
	stream(false);
	__atomic_store_n(&ring_out, __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
	hakios_say("sound: played for %llu ms: silence put in %u times, late %u times, %u ms between two looks at the most%s\n", (now_us() - began) / 1000,
	    dry - was_dry, late - was_late, longest * 1000 / HAKIOS_AUDIO_RATE, ok ? "" : "; BROKEN OFF");
	return ok;
}

static void
sound_thread(__unused void *parameter, __unused wait_result_t result)
{
	unsigned answer = 0;
	bool ready;

	if (!block_up()) {
		return;
	}
	block_route();
	for (unsigned tried = 0; answer < 2 && tried < TRIES; tried++) {
		sleep_ms(250 * tried);
		answer = amplifiers_ready();
	}
	ready = answer != 0;                    /* (one speaker is better than none) */
	hakios_guard_configure(true, gain);
	hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
	__atomic_store_n(&running, true, __ATOMIC_RELEASE);
	hakios_say("sound: %u of 2 speakers ready: %u/8 dB under the most, %u/8 dB of gain before the guard\n", answer, most_below, gain);
	hakios_audio_set_sink("the speakers (ABOX, two CS35L41)", take);
	/*
	 * No motor yet, but Darwin's haptics go to an audio device of our plug-in that needs none (components/audio): without
	 * their server the ringtones, which bring their own vibration, waited 6 s for it and then did not play.
	 */
	HakiosHapticsReady();
	tone();
	for (unsigned failed = 0; failed < TRIES && !leaving;) {
		if (__atomic_load_n(&wanted, __ATOMIC_ACQUIRE) == 0) {
			assert_wait((event_t)&wanted, THREAD_UNINT);
			if (__atomic_load_n(&wanted, __ATOMIC_ACQUIRE) != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			continue;
		}
		ready = ready || amplifiers_ready() != 0;
		ready = ready && play();
		failed = ready ? 0 : failed + 1;
	}
	if (!leaving) {
		hakios_say("sound: the speakers failed %u times in a row: SILENT until the run ends\n", TRIES);
	}
	hakios_audio_set_sink("nowhere", NULL);
}

void
hakios_exynos_sound_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sound", &on, sizeof(on)) || on == 0) {
		return;
	}
	PE_parse_boot_argn("sound_below", &most_below, sizeof(most_below));
	PE_parse_boot_argn("sound_gain", &gain, sizeof(gain));
	PE_parse_boot_argn("sound_tone", &tone_ms, sizeof(tone_ms));
	most_below = MIN(most_below, L41_LEAST);
	gain = MIN(gain, HAKIOS_GUARD_MAX_GAIN);
	pmu = ml_io_map(PMU_ALIVE, 0x4000);
	clocks_at = ml_io_map(CLOCKS, 0x4000);
	abox = ml_io_map(ABOX, 0x10000);
	buffer = hakios_exynos_abox_memory(ABOX_MEMORY_SPEAKERS, DMA_BYTES, &buffer_physical);
	if (buffer == 0 || !exynos_pins_map()) {
		hakios_say("sound: the loader kept no memory below 4 GB (lowdma=): none for the sound block to read\n");
		return;
	}
	if (kernel_thread_start_priority((thread_continue_t)sound_thread, NULL, 90, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios sound");
		thread_deallocate(thread);
	}
}

/* On a run's way out, nobody else running: the amplifiers into their reset, the DMA off the memory that is about to be reused. */
void
hakios_exynos_sound_quiesce(void)
{
	leaving = true;
	if (!running) {
		return;
	}
	for (EACH(a)) {
		exynos_pin_drive(a->reset, false);
	}
	stream(false);
}
