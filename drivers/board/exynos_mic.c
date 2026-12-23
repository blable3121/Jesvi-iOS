/*
 * The main microphone of an Exynos 990 Galaxy, for Darwin's audio server: /dev/hakios-mic, one channel of 16-bit samples at
 * 48 kHz (components/audio/audio_plugin.c, the device "Codec"). It listens only while the device is open.
 *
 *   the microphone (one bit at 3.072 MHz) -> the converters of the chip's always-listening part ("VTS") -> its serial
 *   link -> the sound block's bus 6 -> DMA 4 towards memory -> a ring -> read()
 *
 * That part of the chip is on an island of its own: its clocks and the bridges to it first, then its power, then the
 * firmware's word that the processors may reach it, and only then a register of it: one touched before stops the whole
 * phone. The link carries eight channels from three converters and is silent unless all three run, though one microphone
 * is all that is listened to here. The microphone's own supply is a switch on gpp4-1, behind a supply of the main power
 * chip, which are both off while nobody listens.
 *
 * How it goes is Samsung's (vts_s_lif_soc.c, vts_s_lif_clk_table.c, facts); that it goes without VTS' firmware, the sound
 * block's words for it and the three converters, the iOS 16 port of these phones found out (redwood_exynos_sound.c,
 * APSL-2.0: NOTICE.md).
 *
 *   mic=0           off (it is there with sound=1)
 *   mic_listen=S    it listens for S seconds from the start, for nobody, and says every second how loud it was
 */
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/audio.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "exynos_pins.h"
#include "exynos_abox.h"
#include "exynos_power.h"

#define CLOCKS_APM              0x15800000ull
#define CLOCKS_BUS1             0x1a400000ull
#define CLOCKS_VTS              0x15500000ull
#define SYSTEM_VTS              0x15511000ull   /* which converters run, and where their clocks go */
#define LINK_VTS                0x15340000ull
#define CONVERTERS_VTS          0x15350000ull   /* 64 KB each */
#define CONVERTERS              3
#define APM_PLL                 0x158b0000ull   /* the always-on part's own oscillator, held to the crystal */
#define APM_SYSTEM              0x15820000ull
#define POWER_VTS               0x2d00u         /* in the PMU */
#define POWER_VTS_ACCESS        0x15410204u

#define SUPPLY_PIN              1               /* of gpp4 */
#define LINK_BUS                6               /* the sound block's serial bus, its clock from the link */
#define LINK_DMA                ABOX_DMA_IN(4)
#define CHANNELS                8               /* 32 bits each, the low 24 a sample */
#define DMA_FRAMES              2048u           /* 43 ms */
#define DMA_BYTES               (DMA_FRAMES * CHANNELS * 4)
#define DMA_PIECE_BYTES         (DMA_BYTES / 2)

#define LOOK_MS                 8
#define RING_FRAMES             16384u          /* a power of two */
#define KEEP_FRAMES             960u            /* 20 ms: how far behind the microphone a reader is kept */
#define MOST_FRAMES             4800u           /* 100 ms: more than this waiting, and the oldest is skipped */
#define TRIES                   3
#define SETTLES_FRAMES          4800u           /* 100 ms: the microphone's own knock as it comes to life, as loud as can be */
#define RISES_FRAMES            2400u           /* 50 ms: and from silence up to what it hears */

static vm_offset_t abox, sound_clocks, apm, apm_pll, apm_system, bus1, vts, system_vts, slink, buffer;
static uint32_t buffer_physical;
static int16_t ring[RING_FRAMES];
static uint32_t ring_in, ring_out;
static bool primed;                             /* the reader is KEEP_FRAMES behind; false after it ran dry */
static uint32_t opened;
static volatile bool listening, leaving;
static uint32_t listen_seconds;

/* ---- the path ------------------------------------------------------------------------------------------------- */

static void
bridges_open(void)
{
	static const struct { bool of_bus1; uint16_t gate, request; } bridges[] = {
		{ false, 0x2010, 0x3060 }, { false, 0x2044, 0x3078 }, { false, 0x205c, 0x3080 }, { false, 0x2064, 0 },
		{ true, 0x2034, 0x3088 }, { true, 0x2084, 0x30d8 }, { true, 0x20b4, 0x3108 },
	};

	for (unsigned i = 0; i < sizeof(bridges) / sizeof(bridges[0]); i++) {
		const vm_offset_t clocks = bridges[i].of_bus1 ? bus1 : apm;

		clock_gate(clocks + bridges[i].gate);
		if (bridges[i].request != 0) {
			clock_request(clocks + bridges[i].request);
		}
	}
}

/* The microphone's clock 3.072 MHz, its converters' 12.288, the link's 9.216: all from the sound block's PLL. */
static void
clocks_on(void)
{
	wr(apm_pll + 0x4, 0x726);
	wr(apm_system + 0x440, 0x111);
	for (unsigned waited = 0; (rd(apm_system + 0x444) & 1) == 0 && waited < 10000; waited += 10) {
		spin_us(10);
	}
	clock_set(apm + 0x640, 1u << 4, 1u << 4);
	clock_set(apm + 0x1004, 1, 1);
	clock_set(sound_clocks + 0x1818, 0x1ff, 15);
	clock_gate(sound_clocks + 0x2000);
	clock_set(vts + 0x600, 1u << 4, 1u << 4);
	clock_set(vts + 0x1004, 0x1ff, 1);
	clock_set(vts + 0x1804, 0x1ff, 5);
	clock_set(vts + 0x180c, 0x1ff, 3);
	clock_set(vts + 0x1808, 0x1ff, 3);
	clock_set(vts + 0x100c, 0x1ff, 1);
	clock_set(vts + 0x181c, 0x1ff, 7);
	/* bus 6 of the sound block takes its clock from the link */
	clock_set(sound_clocks + 0x1024, 0x3, 1);
	clock_set(sound_clocks + 0x1844, 0x1ff, 0);
	clock_gate(sound_clocks + 0x2038);
	clock_request(sound_clocks + 0x3038);
}

static vm_offset_t
converter(unsigned n)
{
	static vm_offset_t at[CONVERTERS];

	if (at[n] == 0) {
		at[n] = ml_io_map(CONVERTERS_VTS + 0x10000 * n, 0x1000);
	}
	return at[n];
}

static void
supply(bool on)
{
	(void)hakios_exynos_power_write(EXYNOS_POWER_LDO13, on ? EXYNOS_POWER_LDO_ON : 0);
	(void)hakios_exynos_power_write(EXYNOS_POWER_LDO14, on ? EXYNOS_POWER_LDO_ON : 0);
	hakios_exynos_gpp4(SUPPLY_PIN, on);
}

static void
link_on(void)
{
	static const struct { uint16_t at; uint32_t value; } setup[] = {
		{ 0x104, 0x2017 }, { 0x108, 0x2017 }, { 0x110, ~0u }, { 0x114, 7 },     /* its format, how long, from all three */
		{ 0x118, 0x800000 }, { 0x11c, 0x800000 }, { 0x120, 0x800000 }, { 0x124, 0x800000 }, { 0x128, 1 }, { 0x12c, 1 },
		{ 0x130, 1 }, { 0x134, 1 }, { 0x138, 0x76543210 }, { 0x100, 0x101 }, { 0x10c, 0x11 },
	};

	/* the microphone's clock and data */
	for (unsigned pin = 0; pin <= 3; pin += 3) {
		exynos_pin_function(EXYNOS_PIN(PINS_VTS, 0, pin), 2);
		exynos_pin_set_field(EXYNOS_PIN(PINS_VTS, 0, pin), BANK_PULL, 1);
	}
	wr(system_vts, rd(system_vts) | 7u << 6);
	wr(system_vts + 0x10, 7);
	wr(system_vts + 0x14, 0x38);
	for (unsigned n = 0; n < CONVERTERS; n++) {
		wr(converter(n) + 0x04, 0x8c63004c);
		wr(converter(n) + 0x08, 0x1717);
		wr(converter(n) + 0x10, 0x85);
		wr(converter(n), 0xa0030000);
	}
	for (unsigned i = 0; i < sizeof(setup) / sizeof(setup[0]); i++) {
		wr(slink + setup[i].at, setup[i].value);
	}
	wr(slink + 0x300, 0);                    /* (its own DMA, which nobody reads) */
}

static void
capture_on(void)
{
	static const struct { uint16_t at; uint32_t value; } matrix[] = {
		{ 0x0304, 0x00000000 }, { 0x0310, 0x00032170 }, { 0x0328, 0x02000000 }, { 0x032c, 0x02000200 }, { 0x0330, 0x02000400 },
		{ 0x0334, 0x02000600 }, { 0x0338, 0x00800800 }, { 0x034c, 0x02c00a00 }, { 0x0350, 0x01a00cc0 }, { 0x0354, 0x01a00e60 },
		{ 0x0358, 0x01901000 }, { 0x4000, 0x9bb000bc }, { 0x4010, 0x00010000 }, { 0x4014, 0x00000ccc }, { 0x4018, 0x00010000 },
		{ 0x401c, 0x00000ccc },
	};
	const vm_offset_t dma = abox + LINK_DMA, bus = abox + ABOX_BUS(LINK_BUS);

	wr(abox + ABOX_KEEPS_CLOCK, rd(abox + ABOX_KEEPS_CLOCK) | ABOX_KEEPS_BUS_CLOCK(LINK_BUS));
	wr(dma + DMA_CONTROL, rd(dma + DMA_CONTROL) & ~DMA_ON);
	wr(bus + BUS_CONTROL, rd(bus + BUS_CONTROL) & ~BUS_IN);
	for (unsigned i = 0; i < sizeof(matrix) / sizeof(matrix[0]); i++) {
		wr(abox + matrix[i].at, matrix[i].value);
	}
	wr(abox + ABOX_DMAS_FROM, (rd(abox + ABOX_DMAS_FROM) & ~(0x1fu << 20)) | 14u << 20);    /* DMA 4: the serial bus 6 */
	wr(bus + BUS_FORMAT, 0x175d75d7);
	abox_memory_write(buffer, NULL, DMA_BYTES);
	wr(dma + DMA_BEGIN, buffer_physical);
	wr(dma + DMA_END, buffer_physical + DMA_BYTES);
	wr(dma + DMA_PIECE, DMA_PIECE_BYTES);
	wr(dma + DMA_FROM, buffer_physical);
	wr(dma + DMA_VOLUME, 0x800000);
	wr(dma + DMA_VOLUME_STEP, 0x10000);
	wr(dma + DMA_BITS, 2);
	wr(dma + DMA_CONTROL, 0x00201720);      /* eight channels of 24 bits */
	wr(bus + BUS_CONTROL, 0x01880010 | BUS_IN);
	wr(dma + DMA_CONTROL, 0x00201720 | DMA_ON);
}

static bool
path_on(void)
{
	bridges_open();
	if (!hakios_exynos_part_on(POWER_VTS, POWER_VTS_ACCESS)) {
		hakios_say("mic: its part of the chip does not come under power\n");
		return false;
	}
	clocks_on();
	supply(true);
	sleep_ms(5);
	link_on();
	capture_on();
	sleep_ms(20);                           /* (what comes first is the filters', not the room's) */
	return true;
}

static void
path_off(void)
{
	wr(abox + LINK_DMA + DMA_CONTROL, rd(abox + LINK_DMA + DMA_CONTROL) & ~DMA_ON);
	wr(abox + ABOX_BUS(LINK_BUS) + BUS_CONTROL, rd(abox + ABOX_BUS(LINK_BUS) + BUS_CONTROL) & ~BUS_IN);
	wr(slink + 0x100, 0);
	wr(slink + 0x114, 0);
	for (unsigned n = 0; n < CONVERTERS; n++) {
		wr(converter(n), rd(converter(n)) & ~(1u << 31));
	}
	supply(false);
}

/* ---- the device ----------------------------------------------------------------------------------------------- */

static int
mic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (__atomic_load_n(&opened, __ATOMIC_ACQUIRE) == 0) {
		ring_out = __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE);         /* (not what the last one left unread) */
		primed = false;
		__atomic_store_n(&opened, 1, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&opened);
	}
	return 0;
}

static int
mic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	__atomic_store_n(&opened, 0, __ATOMIC_RELEASE);
	return 0;
}

/* It gives what has come and never waits: nothing, until the reader is far enough behind not to run dry again. */
static int
mic_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	const uint32_t in = __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE);
	uint32_t wants = (uint32_t)(MIN(uio_resid(uio), (user_ssize_t)(RING_FRAMES * 2)) / 2), there = in - ring_out;

	if (there > MOST_FRAMES) {
		ring_out = in - KEEP_FRAMES;
		there = KEEP_FRAMES;
	}
	if (!primed && there < KEEP_FRAMES) {
		return 0;
	}
	primed = there >= wants;
	for (wants = MIN(wants, there); wants != 0;) {
		const uint32_t at = ring_out % RING_FRAMES, count = MIN(wants, RING_FRAMES - at);
		const int error = uiomove((caddr_t)&ring[at], (int)(count * 2), uio);

		if (error != 0) {
			return error;
		}
		ring_out += count;
		wants -= count;
	}
	return 0;
}

static const struct cdevsw mic_cdevsw = {
	.d_open = mic_open, .d_close = mic_close, .d_read = mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* ---- listening ------------------------------------------------------------------------------------------------ */

/* Until the device is closed. False: nothing came. */
static bool
listen(void)
{
	const vm_offset_t dma = abox + LINK_DMA;
	uint32_t last, heard = 0, loudest = 0, seconds = 0, young = 0;
	uint64_t moved = now_us(), sum = 0, total = 0;
	bool ok = true;

	if (!path_on()) {
		return false;
	}
	listening = true;
	last = abox_dma_at(dma, DMA_PIECE_BYTES, DMA_BYTES) / (CHANNELS * 4);
	while (!leaving && (__atomic_load_n(&opened, __ATOMIC_ACQUIRE) != 0 || seconds < listen_seconds)) {
		const uint32_t at = abox_dma_at(dma, DMA_PIECE_BYTES, DMA_BYTES) / (CHANNELS * 4);
		uint32_t in = ring_in;

		for (; last != at; last = (last + 1) % DMA_FRAMES) {
			int16_t sample = (int16_t)(((volatile uint32_t *)buffer)[last * CHANNELS] >> 8);

			if (young < SETTLES_FRAMES + RISES_FRAMES) {
				sample = young < SETTLES_FRAMES ? 0 :
				    (int16_t)((int32_t)sample * (int32_t)(young - SETTLES_FRAMES) / (int32_t)RISES_FRAMES);
				young++;
			}
			const uint32_t level = (uint32_t)(sample < 0 ? -(int32_t)sample : sample);

			ring[in++ % RING_FRAMES] = sample;
			loudest = MAX(loudest, level);
			sum += (uint64_t)level;
			heard++;
			moved = 0;
		}
		__atomic_store_n(&ring_in, in, __ATOMIC_RELEASE);
		if (moved == 0) {
			moved = now_us();
		} else if (now_us() - moved > 200000) {
			hakios_say("mic: NOTHING COMES (%#x, the link %#x)\n", rd(dma + DMA_STATE), rd(slink + 0x48));
			ok = false;
			break;
		}
		if (heard >= HAKIOS_AUDIO_RATE) {
			seconds++;
			total += heard;
			if (seconds <= listen_seconds || seconds == 1) {
				hakios_say("mic: second %u: %llu on average, %u at the loudest, of 32768\n", seconds, sum / heard, loudest);
			}
			heard = loudest = 0;
			sum = 0;
		}
		sleep_ms(LOOK_MS);
	}
	listening = false;
	listen_seconds = 0;
	path_off();
	hakios_say("mic: listened for %llu ms%s\n", (total + heard) * 1000 / HAKIOS_AUDIO_RATE, ok ? "" : "; BROKEN OFF");
	return ok;
}

static void
mic_thread(__unused void *parameter, __unused wait_result_t result)
{
	int major;

	while (!hakios_exynos_abox(&abox, &sound_clocks)) {
		if (leaving) {
			return;
		}
		sleep_ms(100);
	}
	major = cdevsw_add(-1, &mic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mic") == NULL) {
		hakios_say("mic: /dev/hakios-mic cannot be made\n");
		return;
	}
	for (unsigned failed = 0; failed < TRIES && !leaving;) {
		if (__atomic_load_n(&opened, __ATOMIC_ACQUIRE) == 0 && listen_seconds == 0) {
			assert_wait((event_t)&opened, THREAD_UNINT);
			if (__atomic_load_n(&opened, __ATOMIC_ACQUIRE) != 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			continue;
		}
		failed = listen() ? 0 : failed + 1;
	}
	if (!leaving) {
		hakios_say("mic: it failed %u times in a row: DEAF until the run ends\n", TRIES);
	}
}

void
hakios_exynos_mic_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sound", &on, sizeof(on)) || on == 0 || (PE_parse_boot_argn("mic", &on, sizeof(on)) && on == 0)) {
		return;
	}
	PE_parse_boot_argn("mic_listen", &listen_seconds, sizeof(listen_seconds));
	apm = ml_io_map(CLOCKS_APM, 0x4000);
	bus1 = ml_io_map(CLOCKS_BUS1, 0x4000);
	vts = ml_io_map(CLOCKS_VTS, 0x4000);
	system_vts = ml_io_map(SYSTEM_VTS, 0x1000);
	apm_pll = ml_io_map(APM_PLL, 0x1000);
	apm_system = ml_io_map(APM_SYSTEM, 0x1000);
	slink = ml_io_map(LINK_VTS, 0x1000);
	buffer = hakios_exynos_abox_memory(ABOX_MEMORY_MICROPHONE, DMA_BYTES, &buffer_physical);
	if (buffer == 0 || !exynos_pins_map()) {
		return;                         /* (said by the speakers) */
	}
	if (kernel_thread_start_priority((thread_continue_t)mic_thread, NULL, 85, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios mic");
		thread_deallocate(thread);
	}
}

/* On a run's way out: its DMA off the memory that is about to be reused. */
void
hakios_exynos_mic_quiesce(void)
{
	leaving = true;
	if (listening) {
		wr(abox + LINK_DMA + DMA_CONTROL, rd(abox + LINK_DMA + DMA_CONTROL) & ~DMA_ON);
	}
}
