/*
 * The Exynos 990 Galaxys' speakers (drivers/board/exynos_sound.c with cs35l41.h and guard.c), run as they are against a
 * model: the sound block's DMA that reads its ring at 48 kHz, its serial bus, and two amplifiers on two pins that speak
 * I2C. What Darwin writes comes out without a hole; nothing runs while nothing plays; what goes wrong is switched off and
 * tried again, not for ever.
 */
#include <pthread.h>
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include <sys/board/audio.h>
#include "board/guard.c"
#include "board/exynos_sound.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)
extern char log_text[];

/* ---- registers: words by address, and what reading or writing some of them does ------------------------------------ */

#define WORDS 65536
static struct { uint64_t at; uint32_t value; } words[WORDS];
static pthread_mutex_t model = PTHREAD_MUTEX_INITIALIZER;

static uint32_t *
reg(uint64_t at)
{
	for (unsigned i = (unsigned)(at * 2654435761u >> 8) % WORDS;; i = (i + 1) % WORDS) {
		if (words[i].at == at || words[i].at == 0) {
			words[i].at = at;
			return &words[i].value;
		}
	}
}

static bool powered, dma_stands, boot_pll = true;
static uint64_t dma_began;
static _Alignas(16384) uint8_t low_memory[0x20000];
#define LOW     0xd8000000ull
#define DMA3    (ABOX + SPEAKERS_DMA)
#define BUS2    (ABOX + ABOX_BUS(2))

/* the amplifiers' registers: the same words, each chip's far from the other's and from the processor's */
#define CHIP(address, r)        (1ull << 40 | (uint64_t)(address) << 32 | ((r) + 4))
static bool absent[2];
static unsigned resets[2], ups, downs;

static bool stream_runs(void) { return (*reg(DMA3) & 1) != 0 && (*reg(BUS2) & 1) != 0 && !dma_stands; }

static void
chip_reset(unsigned n)
{
	const uint8_t address = n == 0 ? 0x40 : 0x41;

	for (unsigned i = 0; i < WORDS; i++) {
		if (words[i].at >> 32 == (0x100u | address)) {
			words[i].value = 0;
		}
	}
	*reg(CHIP(address, L41_ID)) = L41_IS;
	*reg(CHIP(address, L41_REVISION)) = 0xb2;
	*reg(CHIP(address, L41_FUSES_KIND)) = 2;
	*reg(CHIP(address, L41_FUSES + 4)) = 0x1500;
	*reg(CHIP(address, L41_FUSES + 8)) = 0xa5c30300;        /* (the trims begin: 0x3 in 4 bits, 0 in 1, 0x2e in 6 ...) */
	*reg(CHIP(address, L41_FUSES + 12)) = 0x12345678;
	*reg(CHIP(address, L41_SAYS_4)) = L41_FUSES_READ;
	resets[n]++;
}

static void
chip_wrote(uint8_t address, uint32_t at, uint32_t value)
{
	uint32_t *r = reg(CHIP(address, at));

	if (at == L41_SAYS) {
		*r &= ~value;
		return;
	}
	if (at == L41_POWER && ((*r ^ value) & 1) != 0) {
		if ((value & 1) != 0) {
			ups++;
			CHECK((*reg(BUS2) & 5) == 5, "powered up without a clock");
			*reg(CHIP(address, L41_SAYS)) |= stream_runs() || dma_stands ? L41_IS_UP : 0;
		} else {
			downs++;
			CHECK((*reg(CHIP(address, L41_VOLUME)) >> 3 & 0x7ff) == L41_MUTED, "powered down while loud");
			CHECK((*reg(BUS2) & 5) == 5, "its clock taken before it is down");
			*reg(CHIP(address, L41_SAYS)) |= L41_IS_DOWN;
		}
	}
	*r = value;
}

/* ---- the two lines -------------------------------------------------------------------------------------------- */

#define GPP4    0x10430080ull
#define GPB2    0x10730120ull
static struct {
	bool scl, sda, holds, active, reading;
	unsigned bit, count;
	uint8_t shift, address, bytes[16];
	uint32_t give;
} wire = { .scl = true, .sda = true };

static bool low(unsigned pin) { return (*reg(GPP4) >> pin * 4 & 0xf) == 1 && !(*reg(GPP4 + 4) >> pin & 1); }

static void
wires(void)
{
	const bool scl = !low(2), sda = !low(3) && !wire.holds;

	if (scl && wire.scl && sda != wire.sda) {
		wire.active = !sda;
		wire.bit = wire.count = 0;
		wire.reading = false;
	} else if (scl && !wire.scl && wire.active) {
		if (wire.bit < 8 && !wire.reading) {
			wire.shift = (uint8_t)(wire.shift << 1 | sda);
		} else if (wire.bit == 8 && wire.reading && sda) {
			wire.active = false;
		}
		wire.bit++;
	} else if (!scl && wire.scl && wire.active) {
		if (wire.bit == 8 && !wire.reading) {
			if (wire.count == 0) {
				wire.address = wire.shift >> 1;
				wire.active = (wire.address == 0x40 && !absent[0]) || (wire.address == 0x41 && !absent[1]);
			}
			if (wire.active && wire.count < 16) {
				wire.bytes[wire.count++] = wire.shift;
			}
			wire.holds = wire.active;
			if (wire.active && wire.count == 9) {
				const uint8_t *b = wire.bytes;

				chip_wrote(wire.address, (uint32_t)b[1] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 8 | b[4],
				    (uint32_t)b[5] << 24 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 8 | b[8]);
			}
		} else if (wire.bit == 9) {
			wire.bit = 0;
			wire.holds = false;
			if (wire.count == 1 && (wire.bytes[0] & 1) != 0 && !wire.reading) {
				const uint8_t *b = wire.bytes;

				wire.reading = true;
				wire.give = *reg(CHIP(wire.address, (uint32_t)b[9] << 24 | (uint32_t)b[10] << 16 | (uint32_t)b[11] << 8 | b[12]));
			}
			if (wire.reading) {
				wire.holds = !(wire.give >> 31);
			}
		} else if (wire.reading && wire.bit != 0) {
			wire.give <<= 1;
			wire.holds = wire.bit < 8 && !(wire.give >> 31);
		}
		if (wire.count == 5) {
			memcpy(wire.bytes + 9, wire.bytes + 1, 4);      /* (the register, kept past the second start) */
		}
	}
	wire.scl = scl;
	wire.sda = !low(3) && !wire.holds;
}

/* what the DMA has read, as it went over it: with the model's lock, and always before its place is told */
static int16_t played[48000 * 12];
static volatile uint32_t played_count;

static void
dma_catches_up(void)
{
	static uint64_t began, done;

	if (!stream_runs()) {
		began = 0;
		return;
	}
	if (began != dma_began) {
		began = dma_began;
		done = 0;
	}
	for (const uint64_t now = (now_us() - began) * 48 / 1000; done < now; done++) {
		if (played_count < sizeof(played) / 2) {
			played[played_count++] = ((int16_t *)low_memory)[2 * (done % DMA_FRAMES)];
		}
	}
}

static void *
dma_reads(void *unused)
{
	for (;; usleep(1000)) {
		pthread_mutex_lock(&model);
		dma_catches_up();
		pthread_mutex_unlock(&model);
	}
	return unused;
}

/* ---- the processor's side ------------------------------------------------------------------------------------- */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t
ml_io_map_wcomb(vm_offset_t phys, vm_size_t size)
{
	CHECK(phys >= LOW && phys + size <= LOW + sizeof(low_memory), "memory at %lx", (unsigned long)phys);
	return (vm_offset_t)(low_memory + (phys - LOW));
}

static bool of_block(uint64_t a) { return (a >= CLOCKS && a < CLOCKS + 0x4000) || (a >= ABOX && a < ABOX + 0x10000) || (a >= ABOX_MMU && a < ABOX_MMU + 0x9000); }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t value;

	pthread_mutex_lock(&model);
	CHECK(!of_block(a) || powered, "the block touched without power: %lx", (unsigned long)a);
	value = *reg(a);
	if (a == ABOX + ABOX_MEMORY_THERE) {
		value = *reg(ABOX + ABOX_MEMORY_ASKED);
	} else if (a == DMA3 + DMA_STATE) {
		const uint32_t at = stream_runs() ? (uint32_t)((now_us() - dma_began) * 48 / 1000 % DMA_FRAMES) * 4 : 0;

		dma_catches_up();

		value = (*reg(DMA3) & 1) << 31 | at / DMA_PIECE_BYTES << 20 | at % DMA_PIECE_BYTES;
	} else if (a == GPP4 + 4) {
		value = (value & 0xf3) | (uint32_t)!low(2) << 2 | (uint32_t)wire.sda << 3;
	}
	pthread_mutex_unlock(&model);
	return value;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	pthread_mutex_lock(&model);
	CHECK(!of_block(a) || powered, "the block touched without power: %lx", (unsigned long)a);
	if (a == DMA3 && (v & 1) != 0 && (*reg(a) & 1) == 0) {
		CHECK(*reg(DMA3 + DMA_BEGIN) == LOW && *reg(DMA3 + DMA_END) == LOW + 32768 && *reg(DMA3 + DMA_PIECE) == 4096, "where it reads");
		CHECK((*reg(ABOX_MMU) & 7) == 0, "its addresses are translated");
		dma_began = now_us();
	}
	if (a == GPB2 + 4) {
		for (unsigned n = 0; n < 2; n++) {
			if ((v >> (5 - n) & 1) != 0 && (*reg(a) >> (5 - n) & 1) == 0) {
				chip_reset(n);
			}
		}
	}
	*reg(a) = a == CLOCKS + PLL_RATE && v >> 31 != 0 ? v | 1u << 29 : v;
	if (a == GPP4 || a == GPP4 + 4) {
		CHECK((*reg(GPP4) & 0xff00ffu) == 0x220010, "another pin of the bank: %08x", *reg(GPP4));
		wires();
	}
	pthread_mutex_unlock(&model);
}

static uint32_t supply_reg = 0x24;
bool hakios_exynos_power_read(uint32_t r, uint32_t *v) { CHECK(r == EXYNOS_POWER_SUB_LDO4, "%x", r); *v = supply_reg; return true; }
bool hakios_exynos_power_write(uint32_t r, uint32_t v) { CHECK(r == EXYNOS_POWER_SUB_LDO4, "%x", r); supply_reg = v; return true; }
bool
hakios_exynos_part_on(uint32_t at, uint32_t access)
{
	CHECK(at == 0x1900 && access == 0x18e10204, "%x %x", at, access);
	return powered = true;
}

static hakios_audio_sink_t volatile sink;
static uint32_t volume_below, volume_changes;
static bool volume_muted;
void hakios_audio_set_sink(const char *name, hakios_audio_sink_t to) { (void)name; sink = to; }
void HakiosHapticsReady(void) { }
bool hakios_audio_volume(uint32_t *b, bool *m, uint32_t *g) { *b = volume_below; *m = volume_muted; *g = volume_changes; return volume_changes != 0; }
bool hakios_audio_recording_fed(void) { return false; }
void hakios_audio_record_fed(const int16_t *f, uint32_t n) { (void)f; (void)n; }
uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }

static uint32_t
level_of(uint8_t address)
{
	return *reg(CHIP(address, L41_VOLUME)) >> 3 & 0x7ff;
}

/* Darwin: MS of a 1 kHz tone that loud, ten milliseconds at a time as they pass */
static void
darwin_plays(uint32_t ms, int amplitude_of)
{
	static const int8_t wave[48] = { 0, 13, 26, 38, 50, 61, 71, 79, 87, 92, 97, 99, 100, 99, 97, 92, 87, 79, 71, 61, 50, 38, 26, 13, 0, -13, -26,
		-38, -50, -61, -71, -79, -87, -92, -97, -99, -100, -99, -97, -92, -87, -79, -71, -61, -50, -38, -26, -13 };
	int16_t piece[960];
	const uint64_t began = now_us();

	for (uint32_t done = 0; done < ms; done += 10) {
		for (unsigned i = 0; i < 480; i++) {
			piece[2 * i] = piece[2 * i + 1] = (int16_t)(wave[i % 48] * amplitude_of / 100);
		}
		if (sink != NULL) {
			(void)sink(piece, 480);
		}
		while (now_us() - began < (done + 10) * 1000ull) {
			usleep(500);
		}
	}
}

static void
start(const char *more)
{
	static char line[200];
	pthread_t thread;

	snprintf(line, sizeof(line), "sound=1 lowdma=0xd8000000 lowdma_mb=128 %s", more);
	boot_args = line;
	*reg(GPP4) = 0x00223310;
	*reg(ABOX_MMU) = 4;
	*reg(CLOCKS + PLL_RATE) = boot_pll ? 1u << 31 | 1u << 29 | 45u << 16 | 1u << 8 : 0;
	*reg(CLOCKS + PLL_FRACTION) = boot_pll ? 24319 : 0;
	pthread_create(&thread, NULL, dma_reads, NULL);
	hakios_exynos_sound_init();
	WAIT_FOR(sink != NULL, 6000);
	CHECK(sink != NULL, "never ready: %s", log_text);
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("a_tone_without_a_hole\nsilence_starts_nothing\na_fault\none_speaker\nthe_dma_stands\nthe_pll\n");
		return 0;
	}
	if (strcmp(argv[1], "a_tone_without_a_hole") == 0) {
		uint32_t first = 0, run = 0, longest = 0, last;

		volume_changes = 1;
		volume_below = 16;
		start("");
		CHECK(supply_reg == 0xe4 && resets[0] == 1 && resets[1] == 1, "%x %u %u", supply_reg, resets[0], resets[1]);
		CHECK(*reg(CHIP(0x41, 0x2030)) == 0x3 && *reg(CHIP(0x41, 0x208c)) == 0x2eu << 24, "the trims: %x %x",
		    *reg(CHIP(0x41, 0x2030)), *reg(CHIP(0x41, 0x208c)));
		CHECK((*reg(CHIP(0x41, L41_BUS_SLOTS)) & 0x3f3f) == 0x100 && (*reg(CHIP(0x40, L41_BUS_SLOTS)) & 0x3f3f) == 0x001, "their channels");
		CHECK((*reg(CLOCKS + PLL_RATE) >> 16 & 0x3ff) == 45, "S-Boot's PLL is good: left as it is");
		CHECK(ups == 0 && (*reg(DMA3) & 1) == 0, "nothing runs yet");
		darwin_plays(2000, 8000);
		CHECK(ups == 2, "powered up %u times", ups);
		CHECK(level_of(0x40) == (-(109u + 16) & 0x7ff) && level_of(0x41) == level_of(0x40), "%x %x", level_of(0x40), level_of(0x41));
		volume_muted = true;
		darwin_plays(200, 8000);
		CHECK(level_of(0x40) == L41_MUTED, "muted: %x", level_of(0x40));
		usleep(200000);
		last = played_count;
		while (first < last && played[first] > -100 && played[first] < 100) {
			first++;
		}
		CHECK(last - first > 48 * 1900, "it came out for %u ms", (last - first) / 48);
		for (uint32_t i = first; i < first + 48 * 1900; i++) {
			run = played[i] > -60 && played[i] < 60 ? run + 1 : 0;
			longest = MAX(longest, run);
		}
		CHECK(longest < 5, "a hole of %u frames", longest);
		WAIT_FOR((*reg(DMA3) & 1) == 0, 5000);
		CHECK((*reg(DMA3) & 1) == 0 && (*reg(BUS2) & 1) == 0 && downs == 2, "all off after the last sound: %u", downs);
		volume_muted = false;
		darwin_plays(300, 8000);
		CHECK(ups == 4 && resets[0] == 1, "and on again: %u", ups);
		hakios_exynos_sound_quiesce();
		CHECK((*reg(GPB2 + 4) & 0x30) == 0 && (*reg(DMA3) & 1) == 0, "the run's end");
	} else if (strcmp(argv[1], "silence_starts_nothing") == 0) {
		start("");
		darwin_plays(300, 20);
		CHECK(ups == 0 && (*reg(DMA3) & 1) == 0 && ring_in == 0, "%u, %u frames kept", ups, ring_in);
	} else if (strcmp(argv[1], "a_fault") == 0) {
		start("");
		darwin_plays(300, 8000);
		pthread_mutex_lock(&model);
		*reg(CHIP(0x40, L41_SAYS)) |= 1u << 31;
		pthread_mutex_unlock(&model);
		darwin_plays(1500, 8000);
		CHECK(strstr(log_text, "REPORTS A FAULT") != NULL && resets[0] == 2 && ups == 4, "%u %u", resets[0], ups);
		CHECK((*reg(DMA3) & 1) == 1 && sink != NULL, "it plays again");
	} else if (strcmp(argv[1], "one_speaker") == 0) {
		absent[0] = true;
		start("");
		darwin_plays(300, 8000);
		CHECK(ups == 1 && (*reg(DMA3) & 1) == 1, "the other plays: %u", ups);
	} else if (strcmp(argv[1], "the_dma_stands") == 0) {
		dma_stands = true;
		start("");
		for (unsigned i = 0; i < 40 && sink != NULL; i++) {
			darwin_plays(200, 8000);
		}
		CHECK(sink == NULL && strstr(log_text, "SILENT until the run ends") != NULL, "it goes on trying: %s", log_text);
		CHECK((*reg(DMA3) & 1) == 0, "left on");
	} else {
		boot_pll = false;
		start("");
		CHECK((*reg(CLOCKS + PLL_RATE) >> 16 & 0x3ff) == 181 && (*reg(CLOCKS + PLL_FRACTION) & 0xffff) == 31740 &&
		    (*reg(CLOCKS + PLL_USED) & 0x10) != 0, "%x", *reg(CLOCKS + PLL_RATE));
	}
	if (failures == 0) {
		printf("%s ok\n", argv[1]);
	}
	return failures != 0;
}
