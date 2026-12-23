/*
 * The Exynos 990 Galaxys' microphone (drivers/board/exynos_mic.c), run as it is against a model of the chip's
 * always-listening part and the sound block's DMA: no register of that part before it has its clocks, its bridges, its
 * power and the firmware's leave; the samples as they come, none twice, none lost; all off once nobody listens.
 */
#include <pthread.h>
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/exynos_mic.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)
extern char log_text[];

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

#define BLOCK   0x18c50000ull
#define SOUND   0x18c00000ull
#define DMA4    (BLOCK + LINK_DMA)
#define BUS6    (BLOCK + ABOX_BUS(6))
static bool powered, link_dead, supplied;
static uint64_t dma_began;
static _Alignas(16384) uint8_t memory[0x10000];

/* what the DMA has put into memory by now: channel 0 counts the frames, the others are loud nonsense */
static uint32_t
dma_place(void)
{
	static uint64_t done;
	const bool runs = (*reg(DMA4) & 1) != 0 && (*reg(BUS6) & 2) != 0 && !link_dead && *reg(LINK_VTS + 0x100) == 0x101 &&
	    *reg(CONVERTERS_VTS) >> 31 != 0 && *reg(CONVERTERS_VTS + 0x10000) >> 31 != 0 && *reg(CONVERTERS_VTS + 0x20000) >> 31 != 0;
	const uint64_t now = runs ? (now_us() - dma_began) * 48 / 1000 : 0;

	done = now < done ? 0 : done;
	for (; done < now; done++) {
		uint32_t *frame = (uint32_t *)memory + done % DMA_FRAMES * 8;

		for (unsigned c = 0; c < 8; c++) {
			frame[c] = c == 0 ? (uint32_t)((done % 20000) - 10000) << 8 & 0xffffff : 0x5a5a5a + c;
		}
	}
	return (uint32_t)(now % DMA_FRAMES) * 32;
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

static bool of_vts(uint64_t a) { return a >= 0x15340000 && a < 0x15600000; }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t value;

	pthread_mutex_lock(&model);
	CHECK(!of_vts(a) || powered, "a dead part touched: %lx", (unsigned long)a);
	value = *reg(a);
	if (a == APM_SYSTEM + 0x444) {
		value = *reg(APM_SYSTEM + 0x440) & 1;
	} else if (a == DMA4 + DMA_STATE) {
		const uint32_t at = dma_place();

		value = (*reg(DMA4) & 1) << 31 | at / DMA_PIECE_BYTES << 20 | at % DMA_PIECE_BYTES;
	}
	pthread_mutex_unlock(&model);
	return value;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	pthread_mutex_lock(&model);
	CHECK(!of_vts(a) || powered, "a dead part touched: %lx", (unsigned long)a);
	if (a == DMA4 && (v & 1) != 0) {
		CHECK(*reg(DMA4 + DMA_BEGIN) == 0xd8010000 && *reg(DMA4 + DMA_END) == 0xd8020000 && supplied, "where it writes");
		dma_began = now_us();
	}
	*reg(a) = v;
	pthread_mutex_unlock(&model);
}

bool
hakios_exynos_part_on(uint32_t at, uint32_t access)
{
	CHECK(at == POWER_VTS && access == POWER_VTS_ACCESS, "%x %x", at, access);
	CHECK((*reg(CLOCKS_BUS1 + 0x20b4) & GATE_BY_ITSELF) == 0 && (*reg(CLOCKS_BUS1 + 0x3108) & 3) == REQUEST_MADE, "the bridge first");
	return powered = true;
}

bool hakios_exynos_power_write(uint32_t r, uint32_t v) { CHECK(r == EXYNOS_POWER_LDO13 || r == EXYNOS_POWER_LDO14, "%x", r); (void)v; return true; }
void hakios_exynos_gpp4(unsigned pin, bool high) { CHECK(pin == 1, "%u", pin); supplied = high; }
bool hakios_exynos_abox(vm_offset_t *r, vm_offset_t *c) { *r = BLOCK; *c = SOUND; return true; }
vm_offset_t hakios_exynos_abox_memory(uint32_t at, uint32_t size, uint32_t *p) { CHECK(size == sizeof(memory), "%x", size); *p = 0xd8000000 + at; return (vm_offset_t)memory; }

/*
 * a program reads for MS, ten milliseconds at a time; how many frames came: silence while the microphone comes to life, a
 * rise, and from there on all of them one after the other
 */
static uint32_t
darwin_records(uint32_t ms)
{
	uint32_t came = 0, breaks = 0, knocks = 0;
	int16_t piece[512], last = 0;

	for (const uint64_t began = now_us(); now_us() - began < ms * 1000ull; usleep(10000)) {
		size_t done = 0;

		CHECK(fake_dev_pread("hakios-mic", piece, sizeof(piece), 0, &done) == 0, "a read");
		for (size_t i = 0; i < done / 2; i++, came++) {
			knocks += came < SETTLES_FRAMES && piece[i] != 0;
			breaks += came > SETTLES_FRAMES + RISES_FRAMES && piece[i] != (int16_t)(last == 9999 ? -10000 : last + 1);
			last = piece[i];
		}
	}
	CHECK(breaks == 0 && knocks == 0, "%u breaks, %u frames of its start", breaks, knocks);
	return came;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("it_listens\nnothing_comes\nfor_nobody\n");
		return 0;
	}
	boot_args = strcmp(argv[1], "for_nobody") == 0 ? "sound=1 mic_listen=1" : "sound=1";
	*reg(CLOCKS_BUS1 + 0x20b4) = GATE_BY_ITSELF;
	link_dead = strcmp(argv[1], "nothing_comes") == 0;
	hakios_exynos_mic_init();
	usleep(100000);
	if (strcmp(argv[1], "it_listens") == 0) {
		uint32_t came;

		CHECK(!powered && !supplied, "on for nobody");
		CHECK(fake_dev_open("hakios-mic", 0) == 0, "opened");
		came = darwin_records(1000);
		CHECK(came > 42000 && came < 48500, "%u frames in a second", came);
		CHECK(fake_dev_close("hakios-mic") == 0, "closed");
		WAIT_FOR(!supplied, 1000);
		usleep(20000);
		CHECK(!supplied && (*reg(DMA4) & 1) == 0 && (*reg(BUS6) & 2) == 0 && *reg(CONVERTERS_VTS) >> 31 == 0, "left on");
		CHECK(fake_dev_open("hakios-mic", 0) == 0, "opened again");
		came = darwin_records(400);
		CHECK(came > 12000, "%u frames", came);
		hakios_exynos_mic_quiesce();
		CHECK((*reg(DMA4) & 1) == 0, "the run's end");
	} else if (link_dead) {
		CHECK(fake_dev_open("hakios-mic", 0) == 0, "opened");
		WAIT_FOR(strstr(log_text, "DEAF") != NULL, 4000);
		CHECK(strstr(log_text, "NOTHING COMES") != NULL && strstr(log_text, "DEAF") != NULL && !supplied, "%s", log_text);
	} else {
		WAIT_FOR(strstr(log_text, "listened for") != NULL, 3000);
		CHECK(strstr(log_text, "second 1: ") != NULL && !supplied, "%s", log_text);
	}
	if (failures == 0) {
		printf("%s ok\n", argv[1]);
	}
	return failures != 0;
}
