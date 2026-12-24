/*
 * An Exynos Galaxy's vibration motor (drivers/board/exynos_haptic.c), run as it is against a model of the CS40L25A on its
 * bus: the chip taken out of reset, configured, given a firmware (one made here, of the same form) and started; then what
 * Darwin plays: a tap for a short waveform, a vibration for a long one, cut at the limit; silence for a fault, and a chip in
 * reset at the end of the run.
 */
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/exynos_haptic.c"

uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#include "i2c_model.h"

static struct hakios_board phone = { .name = "c2s", .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
static volatile unsigned ready, gone;
void HakiosHapticsReady(void) { ready++; }
void HakiosHapticsGone(void) { gone++; }

/* ---- the chip ---- */

static struct bank gpp1 = { 0x10430020, 0x33332222, 0xff }, gpp4 = { 0x10430080, 0, 0 };
static struct { uint32_t at, value; } memory[4096];
static uint32_t at_register, gave;
static volatile unsigned buzzes, stops, wrong_strength, resets;
static uint32_t said_gain, fault;

static uint32_t *
cell(uint32_t at)
{
	for (unsigned i = at / 4 * 2654435761u >> 20;; i = (i + 1) & 4095) {
		if (memory[i].at == at || memory[i].at == 0) {
			memory[i].at = at;
			return &memory[i].value;
		}
	}
}

#define XM(word)        (0x02800000u + (word) * 4)
enum { REMAP_AT = 0x100, VIBE_AT = 0x400 };     /* the two programs' words */
enum { BUTTONS, EVENTS, HALO, GAIN, END };
enum { TIMEOUT, WAVES, COMPENSATES, FILLER, FILLER2, TABLE };

static void
chip_starts(void)
{
	static const uint32_t list[] = { 0x1400c3, 0x080100, REMAP_AT, 64, 0, 0, 1, 0xbd, 0x020000, VIBE_AT, 256, 0, 0, 0xbedead };

	memset(memory, 0, sizeof(memory));
	*cell(0x4) = 0xb1;
	*cell(0x1001c) = 2;
	*cell(0x0280018c) = 1;
	for (unsigned i = 0; i < sizeof(list) / 4; i++) {
		*cell(0x0280000c + i * 4) = list[i];
	}
	*cell(XM(VIBE_AT + WAVES)) = 3;
	memory[0].value = memory[0].value;
	resets++;
}

static bool has(unsigned address) { return address == 0x40 && (gpp4.function >> 20 & 0xf) == 1 && (gpp4.level >> 5 & 1); }

static void
chip_wrote(const uint8_t *b, unsigned count)
{
	at_register = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
	gave = 0;
	for (unsigned i = 4; i + 4 <= count; i += 4) {
		const uint32_t at = at_register + i - 4, v = (uint32_t)b[i] << 24 | (uint32_t)b[i + 1] << 16 | (uint32_t)b[i + 2] << 8 | b[i + 3];

		*cell(at) = v;
		if (at == 0x02800190) {
			*cell(at) = 0;
			*cell(0x0280015c) = 4;
		} else if (at == 0x02bc1000) {
			*cell(at) = v & ~0x200u;
			*cell(XM(REMAP_AT + HALO)) = 203;
		} else if (at == 0x13024) {
			*cell(at) = 0xffffffff;
			said_gain = *cell(XM(REMAP_AT + GAIN)) >> 4 & 0x3ff;
			buzzes++;
		} else if (at == XM(REMAP_AT + END)) {
			stops++;
		}
	}
}

static uint8_t
chip_gives(void)
{
	const uint32_t at = at_register + (gave & ~3u);
	uint32_t v = at == 0 ? 0x40a25a : at == 0x10810 ? fault : *cell(at);

	if (at == 0x02800158 && (gave & 3) == 3) {
		(*cell(at))++;
	}
	return (uint8_t)(v >> (24 - (gave++ & 3) * 8));
}

static struct chip chip = { .bank = &gpp1, .scl = 2, .sda = 3, .wrote = chip_wrote, .give = chip_gives, .has = has, .was_scl = true, .was_sda = true };

uint32_t
hakios_test_rd(vm_offset_t a)
{
	struct bank *b = a >= gpp4.at && a < gpp4.at + 0x20 ? &gpp4 : &gpp1;

	CHECK(a - b->at < 0x20, "a read at %#lx", (unsigned long)a);
	if (b == &gpp1 && a - b->at == 4) {
		uint32_t v = b->level & ~0xcu;

		return v | (low(&chip, 2) || chip.hold != 0 ? 0 : 4) | (low(&chip, 3) || chip.sda_low ? 0 : 8);
	}
	return a - b->at == 0 ? b->function : a - b->at == 4 ? b->level : 0;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	struct bank *b = a >= gpp4.at && a < gpp4.at + 0x20 ? &gpp4 : &gpp1;
	const bool ran = has(0x40);

	CHECK(a - b->at <= 4, "a write at %#lx", (unsigned long)a);
	*(a == b->at ? &b->function : &b->level) = v;
	if (b == &gpp1) {
		wires(&chip);
	} else if (!ran && has(0x40)) {
		chip_starts();
	}
}

/* ---- its firmware ---- */

static uint8_t program[2048], waveforms[128];
static unsigned program_size, waveforms_size;
static bool no_file;

static void le(uint8_t *p, uint32_t v, unsigned n) { for (unsigned i = 0; i < n; i++) { p[i] = (uint8_t)(v >> i * 8); } }

static void
algorithm(uint32_t id, const char *const *names, unsigned count)
{
	uint8_t *block = program + program_size, *p = block + 8;

	le(p, id, 4);
	p += 4;
	memset(p, 0, 8);                                /* no name, no description: a word each */
	p += 8;
	le(p, count, 4);
	p += 4;
	for (unsigned i = 0; i < count; i++) {
		const unsigned n = (unsigned)strlen(names[i]);

		le(p, i, 2);
		le(p + 2, 5, 2);
		le(p + 4, n + 1, 4);
		p[8] = (uint8_t)n;
		memcpy(p + 9, names[i], n);
		p += 9 + n;
	}
	while ((p - block) % 4 != 0) {
		*p++ = 0;
	}
	le(block, 0xf2u << 24, 4);
	le(block + 4, (uint32_t)(p - block - 8), 4);
	program_size += (unsigned)(p - block);
}

static void
make_files(void)
{
	static const char *const remap[] = { "GPIO_BUTTONDETECT", "EVENTCONTROL", "HALO_STATE", "GAIN_CONTROL", "ENDPLAYBACK" };
	static const char *const vibe[] = { "TIMEOUT_MS", "NUMBEROFWAVES", "COMPENSATION_ENABLE", "A", "B", "WAVETABLE" };

	memcpy(program, "WMFW", 4);
	le(program + 4, 40, 4);
	program_size = 40;
	algorithm(0x1400c3, remap, 5);
	algorithm(0xbd, vibe, 6);
	le(program + program_size, 0x10u << 24 | 0, 4);         /* 300 bytes of program: three transfers */
	le(program + program_size + 4, 300, 4);
	memset(program + program_size + 8, 0x5a, 300);
	program_size += 308;
	memcpy(waveforms, "WMDR", 4);
	le(waveforms + 4, 16, 4);
	le(waveforms + 16, 5u << 16 | TABLE * 4, 4);
	le(waveforms + 20, 0xbd, 4);
	le(waveforms + 24, 0x02000000, 4);
	le(waveforms + 32, 8, 4);
	memset(waveforms + 36, 0x77, 8);
	waveforms_size = 44;
}

const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk)
{
	const bool first = strcmp(name, "cs40l25a.wmfw") == 0;

	CHECK(strcmp(dir, "fw") == 0 && disk == NULL && (first || strcmp(name, "cs40l20.bin") == 0), "%s/%s", dir, name);
	*size = first ? program_size : waveforms_size;
	return no_file ? NULL : first ? program : waveforms;
}

/* ---- Darwin ---- */

static void
plays(int peak, unsigned ms)
{
	int16_t samples[240];

	for (unsigned i = 0; i < 240; i++) {
		samples[i] = (int16_t)(i % 2 ? peak : -peak);
	}
	for (unsigned t = 0; t < ms; t += 5) {
		CHECK(fake_dev_write("hakios-haptic", samples, sizeof(samples)) == 0, "a write refused");
		usleep(5000);
	}
}

static bool
until(volatile unsigned *what, unsigned n, unsigned ms)
{
	for (; ms > 0 && *what < n; ms--) {
		usleep(1000);
	}
	return *what >= n;
}

int
main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";

	if (argc < 2) {
		printf("tap\nvibration\ntoo_long\nfault\nno_file\nonly_a_look\nthe_end\nother_phone\n");
		return 0;
	}
	alarm(60);
	make_files();
	boot_args = strcmp(what, "too_long") == 0 ? "haptic_after=0 haptic=5 haptic_max_ms=200" : strcmp(what, "only_a_look") == 0 ? "haptic_after=0 haptic=2" : "haptic_after=0 haptic=5 haptic_verify=1";
	no_file = strcmp(what, "no_file") == 0;
	if (strcmp(what, "other_phone") == 0) {
		phone.soc = "sm7325";
	}
	hakios_exynos_haptic_init();
	if (strcmp(what, "other_phone") == 0) {
		usleep(100000);
		CHECK(resets == 0 && ready == 0, "touched");
		goto out;
	}
	if (strcmp(what, "only_a_look") == 0) {
		usleep(300000);
		CHECK(resets == 1 && has(0x40) && ready == 0, "%u starts", resets);
		goto out;
	}
	if (no_file) {
		CHECK(until(&gone, 1, 8000) && resets == 3 && !has(0x40) && ready == 0, "%u starts, ready %u", resets, ready);
		goto out;
	}
	CHECK(until(&ready, 1, 10000), "the motor is not ready");
	CHECK(*cell(0x03800000) == 0x5a5a5a5a && *cell(0x03800000 + 296) == 0x5a5a5a5a && *cell(XM(VIBE_AT + TABLE)) == 0x77777777, "the firmware");
	CHECK(*cell(XM(VIBE_AT + TIMEOUT)) == max_ms + 50, "the chip's own limit: %u", *cell(XM(VIBE_AT + TIMEOUT)));
	CHECK(buzzes == 0, "it moved by itself");
	plays(100, 50);                                 /* silence, or as good as */
	CHECK(buzzes == 0, "silence was felt");
	if (strcmp(what, "tap") == 0) {
		for (unsigned i = 1; i <= 3; i++) {
			plays(20000, 15);
			plays(0, 100);
			CHECK(buzzes == i && stops == i, "%u starts and %u stops for %u taps", buzzes, stops, i);
		}
		CHECK(said_gain == attenuation[34], "the strength: %u", said_gain);
		CHECK(*cell(XM(REMAP_AT + GAIN)) >> 4 == attenuation[34] && taps == 3 && loops == 0, "%u taps, %u vibrations", taps, loops);
		plays(2000, 15);
		plays(0, 100);
		CHECK(said_gain > attenuation[34], "a soft one as strong as a loud one");
	} else if (strcmp(what, "vibration") == 0) {
		plays(20000, 400);
		CHECK(loops == 1 && buzzes == 2 && stops == 1, "%u vibrations, %u starts, %u stops", loops, buzzes, stops);
		plays(0, 80);
		CHECK(stops == 2 && capped == 0, "%u stops", stops);
	} else if (strcmp(what, "too_long") == 0) {
		plays(20000, 400);
		CHECK(capped == 1 && stops == 2 && buzzes == 2, "%u cut, %u stops, %u starts", capped, stops, buzzes);
	} else if (strcmp(what, "fault") == 0) {
		fault = 0x80000000;
		plays(20000, 150);
		CHECK(until(&resets, 2, 3000), "it goes on with a fault");
		fault = 0;
		CHECK(until(&ready, 2, 10000), "it does not come back");
		plays(0, 100);
		plays(20000, 15);
		plays(0, 100);
		CHECK(taps >= 2, "%u taps", taps);
	} else {
		plays(20000, 100);
		hakios_exynos_haptic_quiesce();
		CHECK(!has(0x40) && hakios_exynos_bank_busy == 0, "the chip is left on");
	}
	CHECK((gpp1.function >> 8 & 0xff) == 0x22 || strcmp(what, "the_end") != 0, "the bus is not as found: %x", gpp1.function);
out:
	if (failures == 0) {
		printf("exynos_haptic_test: %s: ok\n", what);
	}
	return failures != 0;
}
