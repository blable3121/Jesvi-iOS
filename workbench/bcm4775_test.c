/*
 * The Exynos 990 Galaxys' sensor hub (drivers/board/bcm4775.c, with board/exynos_spi.h and board/motion.c), run as it is
 * against a model of the SPI controller, the pins, the clocks and the power chip, with a hub behind them: a ROM that takes
 * firmware, then the firmware's program, which answers Samsung's protocol and sends samples. The hub is what the driver
 * was written for, not a chip; it speaks through the same board/bcm4775_core.h, which one fixed packet checks on its own.
 *
 *   bcm4775_test SCENARIO     one scenario a process: the driver keeps its state in statics
 *
 * The driver's clock runs five times as fast as the host's here.
 */
#include <math.h>
#include <semaphore.h>
#include <unistd.h>

#include "fakekernel.h"
#include "board/time.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define FASTER 5
static uint64_t fast_us(void) { return now_us() * FASTER; }
static void fast_wait(void *event, uint32_t ms) { assert_wait_timeout(event, THREAD_UNINT, ms * 1000 / FASTER, NSEC_PER_USEC); }
#define now_us() fast_us()
#define assert_wait_timeout(event, how, ms, unit) fast_wait((event), (ms))
#define HAKIOS_MMIO_TEST 1
#define KERNEL 1
#include "board/bcm4775.c"
#include "board/motion.c"
uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- registers ------------------------------------------------------------------------------------------------ */

/* those that only keep what is written: the clocks', the mode word, the pins' */
static struct keeps { uint32_t at, value, written; } keeps[] = {
	{ 0x1a3320d0, 0, 0 }, { 0x104020d8, 0, 0 }, { 0x10402084, 0, 0 }, { 0x104020a4, 0, 0 }, { 0x10403058, 0x40, 0 },
	{ 0x10401820, 1, 0 }, { 0x10400690, 0x10, 0 }, { 0x10421044, 0, 0 },
#define PINS 8
	{ 0x107300e0, 0x22222222, 0 }, { 0x107300e4, 0x5b, 0 }, { 0x107300e8, 0x11111111, 0 },          /* gpb0 */
	{ 0x10730020, 0x33333333, 0 }, { 0x10730024, 0x91, 0 }, { 0x10730028, 0x11111111, 0 },          /* gpp6 */
	{ 0x15c30260, 0x0000000f, 0 }, { 0x15c30264, 0x00, 0 }, { 0x15c30268, 0x1, 0 },                 /* gpm19 */
	{ 0x15850000, 0xffffffff, 0 }, { 0x15850004, 0x42, 0 }, { 0x15850008, 0x11111111, 0 },          /* gpa0 */
	{ 0x15850020, 0xffffffff, 0 }, { 0x15850024, 0x01, 0 }, { 0x15850028, 0x00000000, 0 },          /* gpa1 */
	{ 0x10430060, 0x00002211, 0 }, { 0x10430064, 0x05, 0 }, { 0x10430068, 0x11111111, 0 },          /* gpp3 */
	{ 0x15850704, 0x22222222, 0 }, { 0x15850904, 0xff, 0 }, { 0x15850a04, 0, 0 },                   /* gpa1's interrupts */
};
static struct keeps *
keeper(uint32_t at)
{
	for (unsigned i = 0; i < sizeof(keeps) / sizeof(keeps[0]); i++) {
		if (keeps[i].at == at) {
			return &keeps[i];
		}
	}
	return NULL;
}
static uint32_t value_of(uint32_t at) { return keeper(at)->value; }
static bool drives(uint32_t bank, unsigned pin, bool high)
{
	return (value_of(bank) >> pin * 4 & 0xf) == 1 && (value_of(bank + 4) >> pin & 1) == high;
}
static unsigned writes_in_all;

/* the power chip */
static uint8_t ldo21 = 0x2c;
static bool power_silent;
bool hakios_exynos_power_read(uint32_t reg, uint32_t *value) { CHECK(reg == 0x15a, "%x", reg); *value = power_silent ? ~0u : ldo21; return !power_silent; }
bool
hakios_exynos_power_write(uint32_t reg, uint32_t value)
{
	CHECK(reg == 0x15a && (value & 0x3f) == 0x2c, "register %x to %x: 1.8 V is the one voltage it may have", reg, value);
	ldo21 = (uint8_t)value;
	return !power_silent;
}

/* ---- the hub -------------------------------------------------------------------------------------------------- */

static uint8_t *firmware;
static size_t firmware_size;
static bool no_firmware;

static struct {
	enum { OFF, ROM, PROGRAM } runs;
	/* how it is */
	bool deaf, says_awake, takes_half, damages, silent, exception;
	unsigned loses;                         /* every so-manieth reliable packet it is sent is lost */
	/* its transport */
	struct shub_tl_rx receiver;
	uint8_t to_us[65536];
	size_t queued;
	uint8_t send, send_reliable, received, reliable;
	bool agreed;
	unsigned acknowledged, reliable_seen, lost, damaged, resets, starts;
	/* its firmware as it came */
	uint8_t *loaded;
	size_t loaded_size;
	unsigned pieces;
	/* its program */
	uint8_t waits_for;                      /* a write's bytes, still to come */
	uint16_t waits_length;
	uint8_t told[256][32];                  /* by instruction: the last bytes written to it */
	unsigned told_times[256];
	bool on[SSP_SENSORS];
	uint32_t ms[SSP_SENSORS];
	uint64_t has;
	uint8_t thresholds[8];
	unsigned times;
} chip = { .has = 1ull << 0 | 1ull << 1 | 1ull << 4 | 1ull << 7 | 1ull << 9 | 1ull << 18 | 1ull << 27 };

static bool host_req(void) { return chip.runs != OFF && chip.queued != 0; }
static void (*handler_of_ring)(void *, uint32_t);
static unsigned rung;
static bool never_rings, attach_fails;
static bool was_asking;

/* (with model_lock held) whether HOST_REQ has just gone up, for somebody who is told of it */
static bool
rises(void)
{
	const bool now = host_req(), up = now && !was_asking;

	was_asking = now;
	return up && handler_of_ring != NULL && !never_rings && !(value_of(0x15850904) & 0x80) && value_of(0x15850020) >> 28 == 0xf &&
	       (value_of(0x15850704) >> 28 & 7) == 3;
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*to)(void *, uint32_t), void *context __unused)
{
	CHECK(intid == 47 && !edge, "%u", intid);
	if (attach_fails) {
		return KERN_FAILURE;
	}
	handler_of_ring = to;
	return KERN_SUCCESS;
}

static void
hub_queue(const uint8_t *p, size_t n)
{
	CHECK(chip.queued + n <= sizeof(chip.to_us), "%zu", chip.queued);
	memcpy(chip.to_us + chip.queued, p, n);
	chip.queued += n;
}

static void
hub_packet(uint16_t flags, const uint8_t *p, size_t n, uint8_t acks_reliable, bool reliable)
{
	struct shub_pkt k = { .seq = chip.send++, .flags = flags, .payload = p, .size = (uint16_t)n };
	uint8_t bytes[2400];
	size_t length;

	k.detail[0] = chip.received;
	k.detail[2] = k.detail[3] = acks_reliable;
	if (reliable) {
		k.flags |= SHUB_F_RELIABLE;
		k.detail[1] = chip.send_reliable++;
	}
	length = shub_tl_build(bytes, sizeof(bytes), &k);
	CHECK(length != 0, "%zu", n);
	if (chip.damages && !(flags & SHUB_F_INTERNAL) && n > 20) {
		bytes[length / 2] ^= 0x04;
		chip.damages = false;
		chip.damaged++;
	}
	hub_queue(bytes, length);
}

static void
hub_call(uint16_t id, const uint8_t *p, uint16_t n, bool reliable)
{
	uint8_t bytes[2100];

	hub_packet(0, bytes, shub_rpc_put(bytes, id, p, n), 0, reliable);
}

/* bytes of Samsung's protocol; long ones in two calls, as the hub cuts them */
static void
hub_words(const uint8_t *p, size_t n)
{
	uint8_t bytes[1100];

	for (size_t at = 0, k; at < n; at += k) {
		k = MIN(n - at, 40);
		bytes[0] = (uint8_t)k;
		bytes[1] = 0;
		memcpy(bytes + 2, p + at, k);
		hub_call(SHUB_RPC_SENSOR_RSP, bytes, (uint16_t)(k + 2), true);
	}
}

static void
hub_frame(const uint8_t *records, uint16_t n)
{
	uint8_t bytes[1100] = { SSP_HUB2AP_WRITE, 0, (uint8_t)n, (uint8_t)(n >> 8) };

	memcpy(bytes + 4, records, n);
	hub_words(bytes, (size_t)n + 4);
}

static void
hub_answer(uint8_t what, uint16_t length)
{
	uint8_t bytes[4 + 64] = { SSP_AP2HUB_READ, 0, (uint8_t)length, 0 };
	uint8_t *d = bytes + 4;

	switch (what) {
	case 0x0f: d[0] = 0x55; break;
	case 0xf4: shub_put32(d, (uint32_t)chip.has); shub_put32(d + 4, (uint32_t)(chip.has >> 32)); break;
	case 0xf0: shub_put32(d, 23030400); break;
	case 0xe1: d[0] = 8; break;
	case 0x47: memcpy(d, chip.thresholds, 8); break;
	default: CHECK(false, "a question it does not know: %02x", what);
	}
	hub_words(bytes, 4 + (size_t)length);
}

static void
hub_told(uint8_t what, const uint8_t *d, uint16_t n)
{
	chip.told_times[what]++;
	memcpy(chip.told[what], d, MIN(n, 32));
	switch (what) {
	case 0xa1:
	case 0xa4:
		CHECK(n == 10 && d[0] < SSP_SENSORS, "%u bytes, sensor %u", n, d[0]);
		CHECK(chip.on[d[0]] == (what == 0xa4), "sensor %u: %02x while it is %s", d[0], what, chip.on[d[0]] ? "on" : "off");
		chip.on[d[0]] = true;
		chip.ms[d[0]] = shub_le32(d + 1);
		break;
	case 0xa2:
		CHECK(n == 5 && chip.on[d[0]], "sensor %u stopped, not on", d[0]);
		chip.on[d[0]] = false;
		break;
	case 0xb6: CHECK(n == 2, "%u", n); break;
	case 0xf1: CHECK(n == 3, "%u", n); break;
	case 0xec: CHECK(n == 1, "%u", n); break;
	case 0xfd: CHECK(n == 27, "%u", n); break;
	case 0xcd: CHECK(n == 12, "%u", n); break;
	case 0x46: CHECK(n == 13, "%u", n); break;
	case 0x54: case 0x91: CHECK(n == 8, "%u", n); break;
	case 0x56: CHECK(n == 4, "%u", n); break;
	case 0xf2: CHECK(n == 8, "%u", n); memcpy(chip.thresholds, d, 8); break;
	case 0xa7: CHECK(n == 8, "%u", n); chip.times++; break;
	default: CHECK(false, "told what it does not know: %02x", what);
	}
}

static void
hub_hears(const uint8_t *p, uint16_t n)
{
	const uint8_t go[4] = { SSP_AP2HUB_WRITE, 0, 0, 0 };

	if (chip.waits_length != 0) {
		CHECK(n == chip.waits_length, "%u bytes of the %u promised", n, chip.waits_length);
		hub_told(chip.waits_for, p, n);
		chip.waits_length = 0;
		return;
	}
	CHECK(n >= 9, "%u", n);
	if (shub_le16(p + 3) == SSP_AP2HUB_READ) {
		hub_answer(p[0], shub_le16(p + 1));
	} else if (n > 9) {
		CHECK(n == 9 + shub_le16(p + 1), "%u", n);
		hub_told(p[0], p + 9, (uint16_t)(n - 9));
	} else {
		chip.waits_for = p[0];
		chip.waits_length = shub_le16(p + 1);
		hub_words(go, 4);
	}
}

static void
hub_calls(const uint8_t *p, size_t n)
{
	size_t at = 0;
	uint16_t id, length;
	const uint8_t *d;
	int more;

	while ((more = shub_rpc_next(p, n, &at, &id, &d, &length)) == 1) {
		if (id == SHUB_RPC_VERSION_REQ) {
			uint8_t v[12];

			shub_put32(v, 0x4775b1);
			shub_put32(v + 4, 0x20);
			shub_put32(v + 8, chip.runs == PROGRAM ? 0x99 : 0);
			hub_call(SHUB_RPC_VERSION, v, 12, false);
		} else if (id == SHUB_RPC_WRITE_MEM && chip.runs == ROM) {
			CHECK(length == 6 + shub_le16(d + 4), "%u", length);
			chip.loaded = realloc(chip.loaded, chip.loaded_size + 3 + length);
			chip.loaded[chip.loaded_size] = 0xf1;
			chip.loaded[chip.loaded_size + 1] = (uint8_t)(length - 2);
			chip.loaded[chip.loaded_size + 2] = (uint8_t)((length - 2) >> 8);
			memcpy(chip.loaded + chip.loaded_size + 3, d, 4);
			memcpy(chip.loaded + chip.loaded_size + 7, d + 6, length - 6u);
			chip.loaded_size += 1u + length;
			chip.pieces++;
		} else if (id == SHUB_RPC_START_APP && chip.runs == ROM) {
			CHECK(length == 4 && shub_le32(d) == 0x00800161, "%x", shub_le32(d));
			CHECK(chip.loaded_size == firmware_size && memcmp(chip.loaded, firmware, firmware_size) == 0, "the firmware came as something else: "
			    "%zu bytes of %zu", chip.loaded_size, firmware_size);
			chip.runs = PROGRAM;
			chip.starts++;
			chip.agreed = false;
			chip.send = 200;
			chip.send_reliable = 7;
			chip.queued = 0;
			return;
		} else if (id == SHUB_RPC_SENSOR_REQ && chip.runs == PROGRAM) {
			CHECK(length == 2 + shub_le16(d), "%u", length);
			hub_hears(d + 2, shub_le16(d));
		} else {
			CHECK(false, "a call it does not know: %x, running %d", id, chip.runs);
		}
	}
	CHECK(more == 0, "a call cut short");
}

static void
hub_takes(const uint8_t *raw, size_t n)
{
	struct shub_pkt k;

	CHECK(shub_tl_parse(raw, n, &k) == SHUB_TL_OK, "a packet of %zu bytes it cannot read", n);
	if (k.flags & SHUB_F_INTERNAL) {
		const uint8_t answer[8] = { SHUB_TLI_SEQ_RESPONSE, k.payload[1], k.seq, 0, 0x30, chip.send, chip.send_reliable, 0 };

		CHECK(k.size == 2 && k.payload[0] == 0, "%u", k.size);
		chip.reliable = 0x30;
		chip.agreed = true;
		hub_packet(SHUB_F_INTERNAL | SHUB_F_IGNORE_SEQID, answer, sizeof(answer), 0, false);
		if (chip.runs == PROGRAM) {
			const uint8_t done[] = { SSP_REC_DEBUG, 5, 0, 'h', 'e', 'l', 'l', 'o', SSP_REC_SENSOR_INIT };

			hub_frame(done, sizeof(done));
		}
		return;
	}
	CHECK(chip.agreed, "a call before the two have agreed on numbers");
	chip.received = k.seq;
	chip.acknowledged += (k.flags & SHUB_F_RELIABLE_ACK) != 0;
	CHECK(!(k.flags & SHUB_F_RELIABLE_ACK) || (uint8_t)(chip.send_reliable - 1 - k.detail[2]) < 64, "%u acknowledged, sent up to %u",
	    k.detail[2], chip.send_reliable - 1);
	if (k.flags & SHUB_F_RELIABLE) {
		if (chip.loses != 0 && ++chip.reliable_seen % chip.loses == 0) {
			chip.lost++;
			return;
		}
		if (k.detail[1] == chip.reliable) {
			hub_packet(SHUB_F_RELIABLE_ACK, NULL, 0, k.detail[1], false);
			return;
		}
		CHECK(k.detail[1] == (uint8_t)(chip.reliable + 1), "%u after %u", k.detail[1], chip.reliable);
		chip.reliable = k.detail[1];
		hub_packet(SHUB_F_RELIABLE_ACK, NULL, 0, k.detail[1], false);
	}
	if (k.size != 0 && !chip.silent) {
		hub_calls(k.payload, k.size);
	}
}

/* the hub's pins as they are now: out of standby its ROM starts */
static void
hub_power(void)
{
	const bool on = (ldo21 & 0xc0) == 0xc0 && drives(0x10730020, 3, true) && !chip.deaf;

	if (on && chip.runs == OFF) {
		CHECK(drives(0x15850000, 5, true), "out of standby with AP_SLEEP low");
		chip.runs = ROM;
		chip.resets++;
		chip.agreed = false;
		chip.send = 100;
		chip.send_reliable = 3;
		chip.queued = 0;
		chip.loaded_size = 0;
		chip.pieces = 0;
		chip.waits_length = 0;
		memset(chip.on, 0, sizeof(chip.on));
		memset(&chip.receiver, 0, sizeof(chip.receiver));
	} else if (!on) {
		chip.runs = OFF;
		chip.queued = 0;
	}
}

/* ---- the SPI controller, and the hub's end of the wire ---------------------------------------------------------- */

static struct {
	uint32_t config, mode, select, usi;
	uint8_t tx[64], rx[64];
	unsigned sent, got;
	bool stuck;
	/* the frame */
	uint32_t at;
	uint8_t kind;
	uint16_t length, offered, taken;
	uint8_t bytes[2100];
	unsigned frames;
} spi = { .usi = 1, .select = 1, .mode = 0x5a };

static uint8_t
hub_exchange(uint8_t out)
{
	const uint32_t at = spi.at++;
	uint8_t back = 0;

	if (chip.runs == OFF) {
		return 0xff;
	}
	if (at == 0) {
		CHECK(drives(0x107300e0, 5, true), "a frame while MCU_REQ is low");
		CHECK(out == 0x58 || out == 0x50, "%02x", out);
		spi.kind = out;
		spi.offered = (uint16_t)MIN(chip.queued, 600);
		return 0x0f;                    /* (7 x 256 bytes it could take) */
	}
	if (at <= 2) {
		spi.length = at == 1 ? out : (uint16_t)(spi.length | out << 8);
		return (uint8_t)(spi.offered >> (8 * (at - 1)));
	}
	if (spi.kind == 0x58 && at >= 3u + spi.length) {
		if (at == 3u + spi.length) {
			spi.taken = chip.takes_half && spi.length > 100 && spi.frames % 3 == 0 ? spi.length / 2 : spi.length;
		}
		return (uint8_t)(spi.taken >> (8 * (at - 3 - spi.length)));
	}
	if (spi.kind == 0x58) {
		spi.bytes[at - 3] = out;
	}
	if (at - 3 < spi.offered) {
		back = chip.to_us[at - 3];
	}
	return back;
}

static void
hub_frame_ends(void)
{
	if (spi.at > 3 && chip.runs != OFF) {
		const size_t gone = MIN(MIN((size_t)spi.offered, spi.kind == 0x58 ? spi.length : spi.at - 3), chip.queued);

		memmove(chip.to_us, chip.to_us + gone, chip.queued - gone);
		chip.queued -= gone;
		if (spi.kind == 0x58) {
			CHECK(spi.at == 5u + spi.length, "%u bytes of a frame of %u", spi.at, spi.length);
			for (unsigned i = 0; i < spi.taken; i++) {
				if (shub_tl_byte(&chip.receiver, spi.bytes[i]) == SHUB_TL_PACKET) {
					hub_takes(chip.receiver.buf, chip.receiver.len);
				}
			}
		}
	}
	spi.frames++;
	spi.at = 0;
}

static void
spi_runs(void)
{
	if ((spi.config & 3) == 3 && spi.usi == 0 && spi.select == 0 && !spi.stuck) {
		for (unsigned i = 0; i < spi.sent; i++) {
			CHECK(spi.got < 64, "its FIFO runs over");
			spi.rx[spi.got++ % 64] = hub_exchange(spi.tx[i]);
		}
		spi.sent = 0;
	}
}

static uint32_t
spi_rd(uint32_t at)
{
	uint8_t first;

	CHECK(value_of(0x104020d8) >> 20 == 3 && value_of(0x10402084) >> 20 == 3 && value_of(0x104020a4) >> 20 == 3, "read without its clocks");
	switch (at) {
	case SPI_CONFIG: return spi.config;
	case SPI_STATUS: return spi.sent << 6 | spi.got << 15;
	case SPI_RX:
		CHECK(spi.got != 0, "an empty FIFO read");
		first = spi.rx[0];
		memmove(spi.rx, spi.rx + 1, 63);
		spi.got -= spi.got != 0;
		return first;
	}
	CHECK(false, "the controller's register %x read", at);
	return 0;
}

static void
spi_wr(uint32_t at, uint32_t v)
{
	CHECK(value_of(0x104020d8) >> 20 == 3 && value_of(0x10402084) >> 20 == 3 && value_of(0x104020a4) >> 20 == 3, "written without its clocks");
	CHECK(at == SPI_USI || spi.usi == 0, "%x written in reset", at);
	switch (at) {
	case SPI_CONFIG:
		if (v & SPI_RESET) {
			CHECK((v & 3) == 0, "reset with its channels on");
			spi.sent = spi.got = 0;
		}
		CHECK((v & 0x1c) == 0x0c, "mode 3, a master: %x", v);
		spi.config = v;
		spi_runs();
		break;
	case SPI_TX:
		CHECK(spi.sent < 64, "its FIFO runs over");
		spi.tx[spi.sent++ % 64] = (uint8_t)v;
		spi_runs();
		break;
	case SPI_SELECT:
		if (spi.select == 0 && v == 1) {
			hub_frame_ends();
		}
		spi.select = v;
		break;
	case SPI_USI:
		CHECK(value_of(0x10421044) == 2, "started as something else than an SPI");
		spi.usi = v;
		break;
	case SPI_MODE: spi.mode = v; break;
	case SPI_INTERRUPTS: case SPI_PACKET: case SPI_SWAP: case SPI_FEEDBACK: CHECK(v == 0, "%x: %x", at, v); break;
	case SPI_PENDING: break;
	default: CHECK(false, "the controller's register %x written", at);
	}
}

/* ---- both together --------------------------------------------------------------------------------------------- */

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t v = 0;

	pthread_mutex_lock(&model_lock);
	if (a >= 0x10650000 && a < 0x10650100) {
		v = spi_rd((uint32_t)a - 0x10650000);
	} else {
		const struct keeps *k = keeper((uint32_t)a);

		CHECK(k != NULL, "a register nobody has: %lx", (unsigned long)a);
		v = k != NULL ? k->value : 0;
		if (a == 0x15850024) {
			v = (v & ~0x80u) | (uint32_t)host_req() << 7;
		} else if (a == 0x15c30264) {
			v = chip.says_awake && chip.runs != OFF && drives(0x107300e0, 5, true);
		}
	}
	pthread_mutex_unlock(&model_lock);
	return v;
}

void
hakios_test_wr(vm_offset_t a, uint32_t value)
{
	bool ring;

	pthread_mutex_lock(&model_lock);
	writes_in_all++;
	if (a >= 0x10650000 && a < 0x10650100) {
		spi_wr((uint32_t)a - 0x10650000, value);
	} else {
		struct keeps *k = keeper((uint32_t)a);

		CHECK(k != NULL, "a register nobody has: %lx", (unsigned long)a);
		if (k != NULL) {
			k->value = value;
			k->written++;
		}
		hub_power();
	}
	ring = rises();
	pthread_mutex_unlock(&model_lock);
	if (ring) {
		rung++;
		handler_of_ring(NULL, 47);
	}
}

static const uint8_t *own_calibration;          /* this phone's, in the image: 25 bytes, and 8 of the light sensor's */
static uint64_t own_calibration_size = 25;

const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out __unused)
{
	if (strcmp(dir, "fw") == 0 && strcmp(name, "bcm_sensorhub_cal.bin") == 0) {
		*size = own_calibration != NULL ? own_calibration_size : 0;
		return own_calibration;
	}
	CHECK(strcmp(dir, "fw") == 0 && strcmp(name, "bcm_sensorhub_a1.bin") == 0, "%s/%s", dir, name);
	*size = firmware_size;
	return no_firmware ? NULL : firmware;
}

static volatile unsigned lights;
static volatile uint32_t millilux;
static volatile bool display = true;
void hakios_als_report(uint32_t m, const char *source __unused) { millilux = m; lights++; }
bool hakios_backlight_display_on(void) { return display; }
static volatile uint32_t panel_light = 500;
uint32_t hakios_backlight_shown(void) { return panel_light; }

/* the hub sends of its own accord */
static void
hub_sends(const uint8_t *records, uint16_t n)
{
	bool ring;

	pthread_mutex_lock(&model_lock);
	if (chip.runs == PROGRAM && !chip.silent) {
		hub_frame(records, n);
	}
	ring = rises();
	pthread_mutex_unlock(&model_lock);
	if (ring) {
		rung++;
		handler_of_ring(NULL, 47);
	}
}

static void
hub_sample(uint8_t sensor, const void *data, uint64_t time)
{
	uint8_t r[2 + 64 + 8] = { SSP_REC_SAMPLE, sensor };
	const unsigned n = ssp_sample_size[sensor];

	memcpy(r + 2, data, n);
	memcpy(r + 2 + n, &time, 8);
	hub_sends(r, (uint16_t)(n + 10));
}

/* ---- the scenarios ---------------------------------------------------------------------------------------------- */

#define WITHIN(ms, condition) ({ bool is = false; for (unsigned t = 0; t < (ms) * 10 && !(is = (condition)); t++) { usleep(100); } is; })
static float as_float(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static struct hakios_motion now(void) { struct hakios_motion m; hakios_motion_latest(&m); return m; }

static void
want(int bits)
{
	int none = 0;
	struct sysctl_req req = { .newptr = &bits, .newlen = sizeof(bits), .oldptr = &none, .oldlen = 0 };

	CHECK(sysctl_sensors_wanted(NULL, NULL, 0, &req) == 0, "%x", bits);
}

static void
begins(const char *args)
{
	boot_args = args;
	hakios_bcm4775_init();
}

#define A(s) (1 << HAKIOS_MOTION_##s)
#define AT_THE_START (chip.on[SSP_ACCEL] && chip.on[SSP_LIGHT] && chip.on[SSP_STEP_COUNTER] && chip.on[SSP_PICKUP])

static void
comes_up(void)
{
	begins("sensors=1");
	CHECK(WITHIN(30000, AT_THE_START), "%s", log_text);
}

static void
not_asked_for(void)
{
	begins("wifi=1");
	usleep(100000);
	CHECK(writes_in_all == 0 && fake_threads_started == 0, "%u", writes_in_all);
}

static void
from_cold(void)
{
	static const uint8_t matrix[27] = { 0xc0, 0x55, 0xa9, 0xcc, 0x45, 0xb5, 0x00, 0x40, 0xdc, 0x36, 0x51, 0xa0, 0x7e, 0x66, 0x02, 0x7a, 0xf5,
	    0x78, 0x0f, 0xe6, 0xb8, 0x00, 0x01, 0xfd, 0x0c, 0x75, 0x48 };
	static const uint8_t limits[8] = { 0x09, 0x60, 0x06, 0x40, 0x3f, 0xf0, 0x03, 0xe8 };

	comes_up();
	CHECK(chip.pieces == 40 && chip.starts == 1 && chip.resets == 1, "%u %u %u", chip.pieces, chip.starts, chip.resets);
	CHECK(ldo21 == 0xec, "%02x", ldo21);
	CHECK(chip.told[0xb6][0] == 1 && chip.told[0xb6][1] == 23, "%u %u", chip.told[0xb6][0], chip.told[0xb6][1]);
	CHECK(chip.told[0xf1][0] == 0 && chip.told[0xf1][1] == 0 && chip.told[0xf1][2] == 4, "%u", chip.told[0xf1][2]);
	CHECK(chip.told_times[0xec] == 1 && chip.told[0xec][0] == 0, "%u", chip.told[0xec][0]);
	CHECK(memcmp(chip.told[0xfd], matrix, 27) == 0, "the magnetometer's matrix");
	CHECK(chip.told_times[0xcd] == 0 && chip.told_times[0x46] == 0, "a calibration nobody has");
	CHECK(memcmp(chip.thresholds, limits, 8) == 0, "%02x %02x", chip.thresholds[0], chip.thresholds[1]);
	CHECK(chip.ms[SSP_ACCEL] == 60 && chip.ms[SSP_LIGHT] == 250, "%u %u", chip.ms[SSP_ACCEL], chip.ms[SSP_LIGHT]);
	CHECK(!chip.on[SSP_GYRO] && !chip.on[SSP_MAG] && !chip.on[SSP_PROXIMITY], "a sensor nobody asked for is on");
	CHECK(chip.times != 0 && now().found == HAKIOS_MOTION_ALL, "%x", now().found);
	CHECK(WITHIN(1000, now().streaming == (A(ACCEL) | A(LIGHT) | A(STEPS) | A(PICKUP))), "%x", now().streaming);
	CHECK(fabsf(as_float(now().rate[0]) - 16.667f) < 0.01f, "%f", (double)as_float(now().rate[0]));
	CHECK(bus.errors == 0 && wire.bad == 0 && hub.bad == 0, "%u %u %u", bus.errors, wire.bad, hub.bad);
	CHECK(rung != 0 && rings == rung, "%u rung, %u heard", rung, rings);
	/* what else is on the pins' banks is as it was */
	CHECK((value_of(0x107300e0) & ~0xf00000u) == 0x22022222 && (value_of(0x107300e4) & ~0x20u) == 0x5b, "%x %x", value_of(0x107300e0), value_of(0x107300e4));
	CHECK((value_of(0x10730020) & ~0xf000u) == 0x33330333 && (value_of(0x10730024) & ~8u) == 0x91, "%x", value_of(0x10730020));
	CHECK(value_of(0x10430060) == 0x22222211 && value_of(0x10430068) == 0x00001111, "%x %x", value_of(0x10430060), value_of(0x10430068));
	CHECK(value_of(0x15850904) == 0x7f && value_of(0x15850704) == 0x32222222 && value_of(0x15850028) == 0x10000000, "%x %x %x",
	    value_of(0x15850904), value_of(0x15850704), value_of(0x15850028));
	CHECK(value_of(0x15850020) == 0xffffffff && value_of(0x15850000) == 0xff1fffff, "%x %x", value_of(0x15850020), value_of(0x15850000));
	CHECK(spi_khz(&bus) == 6250, "%u kHz", spi_khz(&bus));
	CHECK(fake_threads_started == fake_threads_released, "%u %u", fake_threads_started, fake_threads_released);
}

/* what this phone's sensors are off by: told to the hub, kept when it says better, told again to a hub started anew */
static void
calibration_is_kept(void)
{
	uint8_t own[25], better[14] = { SSP_REC_MAG_CAL }, turn[13] = { SSP_REC_GYRO_CAL };

	for (unsigned i = 0; i < sizeof(own); i++) {
		own[i] = (uint8_t)(i + 1);
	}
	own_calibration = own;
	comes_up();
	CHECK(chip.told_times[0xcd] == 1 && memcmp(chip.told[0xcd], own, 12) == 0, "the gyroscope's: %u", chip.told_times[0xcd]);
	CHECK(chip.told_times[0x46] == 1 && memcmp(chip.told[0x46], own + 12, 13) == 0, "the magnetometer's: %u", chip.told_times[0x46]);
	CHECK(field_calibrated == 1, "Darwin's side is not told");
	hub_sends(turn, sizeof(turn));          /* (nothing but zeros: not one) */
	memset(better + 1, 0x5a, 13);
	hub_sends(better, sizeof(better));
	CHECK(WITHIN(5000, calibration[12] == 0x5a), "%s", log_text);
	CHECK(memcmp(calibration, own, 12) == 0 && calibrations == 1, "%u", calibrations);
	chip.silent = true;
	CHECK(WITHIN(30000, chip.resets == 2), "%s", log_text);
	chip.silent = false;
	CHECK(WITHIN(30000, chip.told_times[0x46] == 2 && AT_THE_START), "%s", log_text);
	CHECK(memcmp(chip.told[0x46], better + 1, 13) == 0 && memcmp(chip.told[0xcd], own, 12) == 0, "the hub's own was forgotten");
}

/* the light sensor looks through the panel: the hub is told what panel, how bright it is and what this sensor is off by */
static void
the_panel_over_the_light_sensor(void)
{
	uint8_t own[33];

	memset(own, 1, sizeof(own));
	shub_put32(own + 25, 210);
	shub_put32(own + 29, 4000);             /* (not one a factory writes) */
	own_calibration = own;
	own_calibration_size = sizeof(own);
	comes_up();
	CHECK(chip.told_times[0x54] == 1 && shub_le32(chip.told[0x54]) == 210 && shub_le32(chip.told[0x54] + 4) == 0, "%u", chip.told_times[0x54]);
	CHECK(chip.told_times[0x56] == 1 && shub_le32(chip.told[0x56]) == 2, "%u", chip.told_times[0x56]);
	CHECK(chip.told_times[0x91] == 1 && shub_le32(chip.told[0x91]) == 12750, "%u", shub_le32(chip.told[0x91]));
	panel_light = 520;                      /* (a little: not told) */
	usleep(1500000);
	CHECK(chip.told_times[0x91] == 1, "%u", chip.told_times[0x91]);
	panel_light = 1000;
	CHECK(WITHIN(5000, chip.told_times[0x91] == 2) && shub_le32(chip.told[0x91]) == 25500, "%u", shub_le32(chip.told[0x91]));
}

static void
samples(void)
{
	const int16_t flat[3] = { 0, -2048, 4096 }, field[4] = { 370, -1000, 0, 0x0003 };
	const int32_t turn[3] = { 16400 * 90, -16400, 1 };
	uint8_t light[30] = { 0 }, near[11] = { 1, 0x34, 0x12 }, flood[9 * 16];
	const uint32_t lux = 1234, kelvin = 5000, clear = 77, more = 3, seven = 7;
	const uint8_t up = 1;
	struct hakios_motion m;
	unsigned before;

	comes_up();
	want(HAKIOS_MOTION_ALL);
	CHECK(WITHIN(5000, chip.on[SSP_GYRO] && chip.on[SSP_MAG] && chip.on[SSP_PROXIMITY]), "%s", log_text);
	memcpy(light, &lux, 4);
	memcpy(light + 4, &kelvin, 4);
	memcpy(light + 20, &clear, 4);
	hub_sample(SSP_ACCEL, flat, 111);
	hub_sample(SSP_GYRO, turn, 222);
	hub_sample(SSP_MAG, field, 333);
	hub_sample(SSP_LIGHT, light, 444);
	hub_sample(SSP_PROXIMITY, near, 555);
	hub_sample(SSP_STEP_COUNTER, &more, 666);
	hub_sample(SSP_STEP_COUNTER, &seven, 667);
	hub_sample(SSP_PICKUP, &up, 777);
	CHECK(WITHIN(5000, now().sample[HAKIOS_MOTION_PICKUP].count == 1), "%s", log_text);
	m = now();
	CHECK(fabsf(as_float(m.sample[0].v[2]) - 9.80665f) < 1e-4f && fabsf(as_float(m.sample[0].v[1]) + 4.903325f) < 1e-4f && m.sample[0].v[0] == 0,
	    "%f %f", (double)as_float(m.sample[0].v[2]), (double)as_float(m.sample[0].v[1]));
	CHECK(m.sample[0].hub_time == 111 && m.sample[0].time != 0, "%lu", (unsigned long)m.sample[0].hub_time);
	CHECK(fabsf(as_float(m.sample[1].v[0]) - 1.5707963f) < 2e-5f && fabsf(as_float(m.sample[1].v[1]) + 0.01745329f) < 1e-6f, "%f %f",
	    (double)as_float(m.sample[1].v[0]), (double)as_float(m.sample[1].v[1]));
	CHECK(fabsf(as_float(m.sample[2].v[0]) - 19.98f) < 1e-3f && fabsf(as_float(m.sample[2].v[1]) + 54.f) < 1e-3f && m.sample[2].accuracy == 3, "%f",
	    (double)as_float(m.sample[2].v[0]));
	CHECK(as_float(m.sample[3].v[0]) == 1234.f && as_float(m.sample[3].v[1]) == 5000.f && as_float(m.sample[3].v[2]) == 77.f && millilux == 1234000,
	    "%f, %u", (double)as_float(m.sample[3].v[0]), millilux);
	CHECK(m.sample[4].v[0] == 1 && m.sample[4].v[1] == 0x1234, "%u %u", m.sample[4].v[0], m.sample[4].v[1]);
	CHECK(as_float(m.sample[5].v[0]) == 10.f && m.sample[5].count == 2, "%f", (double)as_float(m.sample[5].v[0]));

	/* nine of them in one frame, a hundred frames as fast as they go: none lost, the ring in order */
	before = now().sample[0].count;
	for (unsigned f = 0; f < 100; f++) {
		for (unsigned i = 0; i < 9; i++) {
			const int16_t v[3] = { (int16_t)(f * 9 + i), 0, 0 };
			const uint64_t t = f * 9 + i;

			flood[i * 16] = SSP_REC_SAMPLE;
			flood[i * 16 + 1] = SSP_ACCEL;
			memcpy(flood + i * 16 + 2, v, 6);
			memcpy(flood + i * 16 + 8, &t, 8);
		}
		hub_sends(flood, sizeof(flood));
		usleep(f % 7 * 100);
	}
	CHECK(WITHIN(10000, now().sample[0].count == before + 900), "%u of 900", now().sample[0].count - before);
	CHECK(ring.count[0] == before + 900, "%u", ring.count[0]);
	for (unsigned i = 0; i < HAKIOS_MOTION_RING; i++) {
		const unsigned at = (before + 900 - HAKIOS_MOTION_RING + i) % HAKIOS_MOTION_RING;

		CHECK(fabsf(as_float(ring.sample[0][at].v[0]) - (float)(900 - HAKIOS_MOTION_RING + i) * 9.80665f / 4096) < 1e-3f, "%u", i);
	}
	CHECK(chip.acknowledged != 0 && wire.bad == 0 && hub.bad == 0, "%u %u %u", chip.acknowledged, wire.bad, hub.bad);
}

static void
follows_what_is_wanted(void)
{
	int32_t bad = 1 << 12, none;
	struct sysctl_req req = { .newptr = &bad, .newlen = 4, .oldptr = &none, .oldlen = 0 };

	comes_up();
	want(A(ACCEL) | HAKIOS_MOTION_FAST(A(ACCEL)) | A(LIGHT) | A(PROXIMITY));
	CHECK(WITHIN(1000, chip.ms[SSP_ACCEL] == 20 && chip.on[SSP_PROXIMITY] && !chip.on[SSP_STEP_COUNTER]), "%u ms", chip.ms[SSP_ACCEL]);
	/* the display off: the proximity sensor (a call) and what a program reads stay */
	display = false;
	CHECK(WITHIN(1000, !chip.on[SSP_LIGHT]), "the light sensor runs with the display off");
	CHECK(chip.on[SSP_PROXIMITY] && chip.on[SSP_ACCEL], "%d %d", chip.on[SSP_PROXIMITY], chip.on[SSP_ACCEL]);
	want(A(ACCEL) | A(LIGHT));
	CHECK(WITHIN(1000, !chip.on[SSP_PROXIMITY] && !chip.on[SSP_ACCEL]), "%d %d", chip.on[SSP_PROXIMITY], chip.on[SSP_ACCEL]);
	CHECK(WITHIN(1000, now().streaming == 0), "%x", now().streaming);
	display = true;
	CHECK(WITHIN(1000, chip.on[SSP_LIGHT] && chip.on[SSP_ACCEL] && chip.ms[SSP_ACCEL] == 60), "%d", chip.on[SSP_ACCEL]);
	CHECK(sysctl_sensors_wanted(NULL, NULL, 0, &req) == EINVAL, "a sensor there is not");
}

static void
says_it_is_awake(void)
{
	chip.says_awake = true;
	comes_up();
	CHECK(response == ANSWERS && strstr(log_text, "MCU_RESP answers") != NULL, "%s", log_text);
}

static void
takes_half_of_it(void)
{
	chip.takes_half = true;
	comes_up();
	CHECK(chip.pieces == 40, "%u", chip.pieces);
}

static void
loses_some(void)
{
	chip.loses = 7;
	comes_up();
	CHECK(chip.lost >= 5 && chip.pieces == 40, "%u lost, %u pieces", chip.lost, chip.pieces);
}

static void
damages_one(void)
{
	comes_up();
	pthread_mutex_lock(&model_lock);
	chip.damages = true;
	pthread_mutex_unlock(&model_lock);
	for (unsigned i = 0; i < 20; i++) {
		const int16_t v[3] = { 1, 2, 3 };

		hub_sample(SSP_ACCEL, v, i);
		usleep(2000);
	}
	CHECK(WITHIN(2000, wire.bad != 0), "%u", chip.damaged);
	CHECK(strstr(log_text, "refused (3)") != NULL, "%s", log_text);
}

static void
nobody_there(void)
{
	chip.deaf = true;
	begins("sensors=1");
	CHECK(WITHIN(60000, strstr(log_text, "no sensors in this run") != NULL), "%s", log_text);
	CHECK(strstr(log_text, "its ROM does not answer") != NULL, "%s", log_text);
	CHECK(drives(0x10730020, 3, false) && drives(0x107300e0, 5, false), "left on");
	CHECK(chip.resets == 0 && now().streaming == 0, "%u", chip.resets);
}

static void
no_firmware_in_the_image(void)
{
	no_firmware = true;
	begins("sensors=1");
	CHECK(WITHIN(30000, strstr(log_text, "no sensors in this run") != NULL), "%s", log_text);
	CHECK(strstr(log_text, "is not in the image") != NULL && chip.starts == 0, "%s", log_text);
}

static void
no_power_chip(void)
{
	power_silent = true;
	begins("sensors=1");
	CHECK(WITHIN(30000, strstr(log_text, "no sensors in this run") != NULL), "%s", log_text);
	CHECK(spi.usi == 1 && value_of(0x10421044) == 0, "its bus was started");
}

static void
its_block_without_a_clock(void)
{
	keeper(0x1a3320d0)->value = 1u << 20;
	begins("sensors=1");
	usleep(300000);
	CHECK(writes_in_all == 0 && strstr(log_text, "left alone") != NULL, "%u: %s", writes_in_all, log_text);
}

static void
only_looked_at(void)
{
	begins("sensors=1 hub=1");
	usleep(300000);
	CHECK(writes_in_all == 0 && strstr(log_text, "hub: supply 2c") != NULL, "%u: %s", writes_in_all, log_text);
}

static void
only_asked_its_version(void)
{
	begins("sensors=1 hub=3");
	CHECK(WITHIN(20000, strstr(log_text, "its ROM: chip 004775b1") != NULL), "%s", log_text);
	usleep(500000);
	CHECK(chip.pieces == 0 && chip.resets == 1 && drives(0x10730020, 3, true), "%u %u", chip.pieces, chip.resets);
}

static void
interrupts_never_come(void)
{
	const int16_t v[3] = { 1, 2, 3 };

	never_rings = true;
	comes_up();
	hub_sample(SSP_ACCEL, v, 1);
	CHECK(rings == 0 && WITHIN(1000, now().sample[0].count == 1), "%u", rings);
}

static void
no_interrupt_to_be_had(void)
{
	const int16_t v[3] = { 1, 2, 3 };

	attach_fails = true;
	comes_up();
	hub_sample(SSP_ACCEL, v, 1);
	CHECK(WITHIN(1000, now().sample[0].count == 1), "%u", rings);
}

static void
falls_silent(void)
{
	const int16_t v[3] = { 1, 2, 3 };

	comes_up();
	pthread_mutex_lock(&model_lock);
	chip.silent = true;
	pthread_mutex_unlock(&model_lock);
	CHECK(WITHIN(20000, drives(0x10730020, 3, false)), "%s", log_text);
	pthread_mutex_lock(&model_lock);
	chip.silent = false;
	pthread_mutex_unlock(&model_lock);
	CHECK(WITHIN(30000, chip.starts == 2 && AT_THE_START), "%s", log_text);
	CHECK(strstr(log_text, "no longer says anything") != NULL, "%s", log_text);
	hub_sample(SSP_ACCEL, v, 1);
	CHECK(WITHIN(1000, now().sample[0].count == 1), "no sample after the second start");
}

static void
bus_gets_stuck(void)
{
	comes_up();
	pthread_mutex_lock(&model_lock);
	spi.stuck = true;
	pthread_mutex_unlock(&model_lock);
	want(HAKIOS_MOTION_ALL);
	CHECK(WITHIN(20000, drives(0x10730020, 3, false)), "%s", log_text);
	pthread_mutex_lock(&model_lock);
	spi.stuck = false;
	pthread_mutex_unlock(&model_lock);
	CHECK(WITHIN(30000, AT_THE_START && chip.on[SSP_GYRO]), "%s", log_text);
	CHECK(bus.errors != 0 && strstr(log_text, "a transfer of") != NULL, "%u", bus.errors);
}

static void
the_run_ends(void)
{
	unsigned before;

	comes_up();
	hakios_bcm4775_quiesce();
	CHECK(drives(0x10730020, 3, false) && drives(0x107300e0, 5, false) && chip.runs == OFF, "still on");
	CHECK(value_of(0x15850904) == 0xff, "%x", value_of(0x15850904));
	usleep(500000);
	before = writes_in_all;
	usleep(300000);
	CHECK(writes_in_all == before && chip.runs == OFF, "its thread goes on");
}

static void
the_run_ends_before_it_began(void)
{
	hakios_bcm4775_quiesce();
	CHECK(writes_in_all == 0, "%u", writes_in_all);
}

static void
numbers(void)
{
	/* a packet by hand: number 1, two bytes, flags 0x300 (so 0x80 and 0x03 after it, and a 0 for each), [0][0xb0 escaped] */
	static const uint8_t payload_bytes[2] = { 0, 0xb0 };
	static const uint8_t is[] = { 0xb0, 0x00, 0x01, 0x02, 0x80, 0x03, 0x00, 0x00, 0x00, 0xb0, 0x03, 0xc9, 0xb0, 0x01 };
	const struct shub_pkt k = { .seq = 1, .flags = 0x300, .payload = payload_bytes, .size = 2 };
	uint8_t bytes[64];
	uint64_t x = 88172645463325252ull;
	const size_t n = shub_tl_build(bytes, sizeof(bytes), &k);

	CHECK(n == sizeof(is) && memcmp(bytes, is, n) == 0, "%zu bytes, sum %02x", n, bytes[11]);
	for (unsigned i = 0; i < 2000000; i++) {
		int64_t v;
		unsigned fraction = i % 45;
		float f;

		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		v = (int64_t)x >> (i % 63);
		f = (float)ldexp((double)(v >> 11), -(int)fraction);
		if (shub_float(v >> 11, fraction) != 0 || f != 0) {
			const float got = as_float(shub_float(v >> 11, fraction));

			CHECK(fabs((double)got - (double)f) <= fabs((double)f) * 1.2e-7, "%lld / 2^%u: %g, not %g", (long long)(v >> 11), fraction, (double)got, (double)f);
			if (failures > 5) {
				return;
			}
		}
	}
	CHECK(shub_float(0, 32) == 0 && as_float(shub_float(1, 0)) == 1.f && as_float(shub_float(-3, 1)) == -1.5f, "the plain ones");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "not_asked_for", not_asked_for }, { "from_cold", from_cold }, { "samples", samples },
		{ "calibration_is_kept", calibration_is_kept }, { "the_panel_over_the_light_sensor", the_panel_over_the_light_sensor },
		{ "follows_what_is_wanted", follows_what_is_wanted }, { "says_it_is_awake", says_it_is_awake },
		{ "takes_half_of_it", takes_half_of_it }, { "loses_some", loses_some }, { "damages_one", damages_one },
		{ "nobody_there", nobody_there }, { "no_firmware_in_the_image", no_firmware_in_the_image }, { "no_power_chip", no_power_chip },
		{ "its_block_without_a_clock", its_block_without_a_clock }, { "only_looked_at", only_looked_at },
		{ "only_asked_its_version", only_asked_its_version }, { "interrupts_never_come", interrupts_never_come },
		{ "no_interrupt_to_be_had", no_interrupt_to_be_had }, { "falls_silent", falls_silent }, { "bus_gets_stuck", bus_gets_stuck },
		{ "the_run_ends", the_run_ends }, { "the_run_ends_before_it_began", the_run_ends_before_it_began }, { "numbers", numbers },
	};

	fake_delay_divisor = 20;
	/* firmware: forty writes of up to 996 bytes, with the bytes that are escaped among them */
	firmware = malloc(40 * 1003);
	for (unsigned i = 0; i < 40; i++) {
		const uint16_t length = (uint16_t)(4 + (i % 5 == 4 ? 1 : 996 - i));

		firmware[firmware_size] = 0xf1;
		firmware[firmware_size + 1] = (uint8_t)length;
		firmware[firmware_size + 2] = (uint8_t)(length >> 8);
		shub_put32(firmware + firmware_size + 3, 0x00800000 + i * 1024);
		for (unsigned b = 0; b < length - 4u; b++) {
			firmware[firmware_size + 7 + b] = (uint8_t)(b * 7 + i * 31);
		}
		firmware_size += 3u + length;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "bcm4775_test %s: %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures != 0);
		}
	}
	return argc >= 2;
}
