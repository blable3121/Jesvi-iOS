/*
 * The sensors of an Exynos 990 Galaxy (the Note20 Ultra; sensors=1): accelerometer, gyroscope, magnetometer, light and
 * proximity, steps, the pick-up gesture. All of them are behind a hub, the small processor inside the Broadcom BCM4775
 * satellite receiver, which this driver powers, loads with its firmware and asks. What travels is board/bcm4775_core.h's
 * matter; the samples go to board/motion.c, which Darwin's side reads.
 *
 *   sensors=1      the hub started, and whatever Darwin's side wants streams (include/board/motion.h)
 *   hub=N          how far (6): 1 looked at only, 2 powered, 3 its ROM asked for its version, 4 the firmware loaded and
 *                  started, 5 its sensors set up, 6 samples
 *   hub_log=1      what the hub says of itself; 2: the first bytes of every message too
 *   hub_rev=N      the board's revision told to the hub (23)
 *
 * What is where (the phone's device tree; Samsung's cmucal-*.c for the clocks):
 *
 *   SPI        USI14 of PERIC0, 0x10650000, on gpp3-4 to -7 (function 2): mode 3, 25 MHz at most, a quarter of that here
 *   MCU_REQ    gpb0-5, out: held high while we talk; MCU_RESP gpm19-0, in: the hub is awake
 *   HOST_REQ   gpa1-7, in, SPI 15 of the GIC: high while the hub has something for us
 *   AP_SLEEP   gpa0-5, out: high, we are awake; NSTDBY gpp6-3, out: the receiver out of standby
 *   supply     LDO21 of the main power chip, 1.8 V
 *
 * The thread sleeps until HOST_REQ's edge. Its interrupt is an edge, not a level as the touch screen's beside it on
 * gpa1: a level would have to be masked and let in again each time, in a register the two drivers would then both change.
 *
 * The motion sensors stop while the display is off, unless a program reads them itself. The proximity sensor's infrared
 * light, which can be seen beside the camera, is on only while somebody asks for it.
 *
 * Ported from the iOS 16 port of the Galaxy S20 (blable3121/Jesvi-iOS, xnu/files/bsd/dev/redwood_ssp.c), after Scion's
 * for the Galaxy S9; APSL-2.0, as they are. The facts are those of Samsung's GPL drivers/sensorhub/brcm.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/motion.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "exynos_pins.h"
#include "exynos_power.h"
#include "exynos_spi.h"
#include "bcm4775_core.h"

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void hakios_als_report(uint32_t millilux, const char *source);   /* the automatic brightness (board/backlight.c) */
extern bool hakios_backlight_display_on(void);
extern uint32_t hakios_backlight_shown(void);

#define MCU_REQ                 EXYNOS_PIN(PINS_PERIC1, 0xe0, 5)
#define MCU_RESP                EXYNOS_PIN(PINS_CMGP, 0x260, 0)
#define HOST_REQ                EXYNOS_PIN(PINS_ALIVE, 0x20, 7)
#define HOST_REQ_INTID          (32 + 15)
#define AP_SLEEP                EXYNOS_PIN(PINS_ALIVE, 0x00, 5)
#define NSTDBY                  EXYNOS_PIN(PINS_PERIC1, 0x20, 3)
#define SPI_PIN(n)              EXYNOS_PIN(PINS_PERIC0, 0x60, 4 + (n))
#define SPI_FUNCTION            2u
#define PULL_DOWN               1u
#define EINT_KIND               (exynos_pins[PINS_ALIVE] + 0x704)       /* gpa1's: four bits a pin */
#define EINT_RISING             3u
#define EINT_MASK               (exynos_pins[PINS_ALIVE] + 0x904)       /* a bit a pin */
#define EINT_PENDING            (exynos_pins[PINS_ALIVE] + 0xa04)       /* ... written 1 to clear */

#define CLOCKS_TOP              0x1a330000u
#define TOP_PERIC0_GATE         0x20d0u
#define FIRMWARE                "bcm_sensorhub_a1.bin"                  /* (made by scripts/mk-fw-sensorhub.py) */
#define CALIBRATION             "bcm_sensorhub_cal.bin"                 /* (this phone's own; may be missing: see calibrate()) */
#define FIRMWARE_ENTRY          0x00800161u

/* what the device tree says of how the chips sit in this phone */
#define PHONE_TYPE              1               /* ssp-ap-type */
#define MOTION_POSITION         0               /* ssp-acc-position, for the gyroscope too: one chip */
#define MAGNETIC_POSITION       4
#define GLASS_TYPE              0
#define PANEL_TYPE              2       /* (by the last digit of the panel's id, which is a 6: from 4 on) */
#define LIGHT_CAL_BYTES         8       /* after the gyroscope's and the compass' in the phone's file */
static const uint8_t magnetic_matrix[27] = {    /* ssp-mag-array */
	0xc0, 0x55, 0xa9, 0xcc, 0x45, 0xb5, 0x00, 0x40, 0xdc, 0x36, 0x51, 0xa0, 0x7e, 0x66,
	0x02, 0x7a, 0xf5, 0x78, 0x0f, 0xe6, 0xb8, 0x00, 0x01, 0xfd, 0x0c, 0x75, 0x48,
};

static struct exynos_spi bus = {
	.name = "hub",
	.at = 0x10650000, .mode_at = 0x10421044, .clocks_at = 0x10400000,
	.gates = { 0x20d8, 0x2084, 0x20a4 }, .request = 0x3058, .divider = 0x1820, .source = 0x0690,
	.ratio = 15, .fifo = 64, .idle_high = true, .second_edge = true,
};

static uint32_t steps = 6, talkative, revision = 23;
static volatile bool leaving;
static bool powered, attached, serving;
static volatile uint32_t rings;                 /* HOST_REQ's interrupts so far */
static volatile bool poked;                     /* what is wanted was changed */
static int wake;

/* ---- the hub's pins ------------------------------------------------------------------------------------------- */

static bool
host_asks(void)
{
	return exynos_pin_level(HOST_REQ);
}

static void
host_rings(__unused void *context, __unused uint32_t intid)
{
	wr(EINT_PENDING, 1u << PIN_OF(HOST_REQ));
	rings++;
	thread_wakeup((event_t)&wake);
}

static void
rings_attach(void)
{
	const uint32_t bit = 1u << PIN_OF(HOST_REQ);

	if (attached) {
		return;
	}
	wr(EINT_MASK, rd(EINT_MASK) | bit);
	wr(EINT_KIND, (rd(EINT_KIND) & ~(0xfu << (PIN_OF(HOST_REQ) * 4))) | EINT_RISING << (PIN_OF(HOST_REQ) * 4));
	exynos_pin_function(HOST_REQ, PIN_INTERRUPT);
	wr(EINT_PENDING, bit);
	attached = gic_v3_spi_attach(HOST_REQ_INTID, false, host_rings, NULL) == KERN_SUCCESS;
	/* (the touch screen's driver changes its own bit of this register from its interrupt: seen to be in, or put in again) */
	for (unsigned i = 0; i < 10 && attached && (i == 0 || (rd(EINT_MASK) & bit) != 0); i++) {
		wr(EINT_MASK, rd(EINT_MASK) & ~bit);
		sleep_ms(1);
	}
}

/* until the hub has something for us, or something is wanted of it, or MS have passed */
static void
wait_for_hub(uint32_t ms)
{
	if (!attached || rings == 0) {
		ms = MIN(ms, serving ? 10u : 2u);       /* (an interrupt that has not been seen to come is not relied on) */
	}
	assert_wait_timeout((event_t)&wake, THREAD_UNINT, ms, NSEC_PER_MSEC);
	if (host_asks() || poked) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

static void
poke(void)
{
	poked = true;
	thread_wakeup((event_t)&wake);
}

/* ---- messages: the SPI's frames ------------------------------------------------------------------------------- */

#define AWAKE_US                1000            /* after MCU_REQ, where MCU_RESP says nothing */
#define FRAMES_AT_ONCE          64

static uint8_t out[SHUB_SSI_FRAME + 8], in[SHUB_SSI_FRAME + 8];
static uint8_t pending[SHUB_SSI_PAYLOAD];
static struct shub_tl_rx receiver;
static uint8_t room;                            /* the hub's last status byte: how much it can take */
static uint32_t frames_said;
static uint64_t bytes_in, bytes_out;
static enum { NOT_KNOWN, ANSWERS, SAYS_NOTHING } response;
static unsigned response_missed;

static void take_packet(const uint8_t *raw, size_t length);
static bool pay_ack(void);

static void
say_frame(const char *way, const uint8_t *p, size_t n)
{
	char line[3 * 24 + 1];
	size_t k = 0;

	if (talkative < 2 || frames_said++ > 4000) {
		return;
	}
	for (size_t i = 0; i < n && i < 24; i++) {
		k += (size_t)snprintf(line + k, sizeof(line) - k, "%02x ", p[i]);
	}
	line[k] = 0;
	hakios_say("hub: %s %zu: %s\n", way, n, line);
}

static bool
transfer(uint32_t length)
{
	bool ok;

	spi_select(&bus, true);
	ok = spi_transfer(&bus, out, in, length);
	spi_select(&bus, false);
	return ok;
}

static void
take_bytes(const uint8_t *p, size_t n)
{
	bytes_in += n;
	for (size_t i = 0; i < n; i++) {
		if (shub_tl_byte(&receiver, p[i]) == SHUB_TL_PACKET) {
			take_packet(receiver.buf, receiver.len);
		}
	}
}

/*
 * The hub woken for a talk. It says on MCU_RESP that it is awake -- on Samsung's kernel; the Galaxy S9's and S20's never
 * said so under ours and took what was sent a millisecond later all the same. So: waited for until it is known which.
 */
static void
wake_hub(void)
{
	const bool before = exynos_pin_level(MCU_RESP);

	exynos_pin_drive(MCU_REQ, true);
	if (response == SAYS_NOTHING || before) {
		sleep_us(AWAKE_US);
		return;
	}
	for (unsigned us = 0; us < 10000; us += 50) {
		if (exynos_pin_level(MCU_RESP)) {
			if (response == NOT_KNOWN) {
				hakios_say("hub: MCU_RESP answers MCU_REQ, after %u us\n", us);
			}
			response = ANSWERS;
			return;
		}
		sleep_us(50);
	}
	if (response == NOT_KNOWN && ++response_missed == 3) {
		response = SAYS_NOTHING;
		hakios_say("hub: MCU_RESP does not answer MCU_REQ: not waited for\n");
	}
}

/* What the hub has for us: its length first, then all of it again with the bytes. */
static bool
receive_frame(void)
{
	uint16_t length, now;

	memset(out, 0, 3);
	out[0] = SHUB_SSI_RX;
	if (!transfer(3)) {
		return false;
	}
	length = shub_le16(in + 1);
	length = length == 0 ? 254 : MIN(length, SHUB_SSI_FRAME - 3);    /* (0: read anyway, as Samsung's driver) */
	memset(out, 0, (size_t)length + 3);
	out[0] = SHUB_SSI_RX;
	if (!transfer((uint32_t)length + 3)) {
		return false;
	}
	room = in[0];
	now = shub_le16(in + 1);
	length = MIN(length, now);
	say_frame("in", in, (size_t)length + 3);
	take_bytes(in + 3, length);
	return true;
}

/* N bytes to the hub, sent again from where it stopped taking them; what it sends meanwhile is taken. */
static bool
send_frame(const uint8_t *p, size_t n)
{
	size_t left = n;

	if (n > sizeof(pending)) {
		return false;
	}
	memcpy(pending, p, n);
	if (shub_ssi_room(room) != 0 && n > shub_ssi_room(room)) {
		sleep_us(1000);
	}
	for (unsigned tries = 0; tries < 3 && left > 0; tries++) {
		uint16_t came, taken;

		out[0] = SHUB_SSI_TX;
		out[1] = (uint8_t)left;
		out[2] = (uint8_t)(left >> 8);
		memcpy(out + 3, pending, left);
		out[3 + left] = out[4 + left] = 0;
		if (!transfer((uint32_t)left + 5)) {
			return false;
		}
		say_frame("out", out, left + 5);
		room = in[0];
		came = shub_le16(in + 1);
		taken = shub_le16(in + 3 + left);
		taken = (uint16_t)MIN(taken, left);
		bytes_out += taken;
		memmove(pending, pending + taken, left - taken);
		if (came > 0) {
			take_bytes(in + 3, MIN(came, left));
		}
		left -= taken;
	}
	return left == 0;
}

/* The hub woken, what it has taken, then P sent (if there is any), then what it has now. */
static bool
talk(const uint8_t *p, size_t n)
{
	const size_t most = SHUB_SSI_PAYLOAD - 8;
	unsigned frames = 0;
	bool ok = true;

	wake_hub();
	for (size_t at = 0; ok;) {
		while (ok && host_asks() && frames++ < FRAMES_AT_ONCE) {
			ok = receive_frame() && pay_ack();
		}
		if (at >= n || !ok) {
			break;
		}
		ok = send_frame(p + at, MIN(n - at, most)) && pay_ack();
		at += MIN(n - at, most);
	}
	exynos_pin_drive(MCU_REQ, false);
	return ok;
}

/* What the hub sends taken for MS, or until done(). */
static void
hear(uint32_t ms, bool (*done)(void))
{
	const uint64_t until = now_us() + (uint64_t)ms * 1000;

	for (uint64_t now = now_us(); now < until && !leaving && (done == NULL || !done()); now = now_us()) {
		if (host_asks()) {
			(void)talk(NULL, 0);
		} else {
			wait_for_hub((uint32_t)((until - now) / 1000) + 1);
		}
	}
}

/* ---- packets --------------------------------------------------------------------------------------------------- */

#define SYNC_ROUNDS             5
#define SYNC_TRIES              6
#define SYNC_MS                 100
#define RELIABLE_MS             500
#define RELIABLE_TRIES          10
#define ACK_EVERY               100

static struct {
	uint8_t send, send_reliable;            /* the next to go out */
	uint8_t received, reliable;             /* the last that came */
	bool reliable_any, synced;
	uint32_t unacknowledged;
	uint8_t acknowledged;                   /* the hub's last word on ours */
	bool acknowledged_any, refused;
	struct { bool any; uint16_t flags; uint8_t reliable; } owed;    /* an acknowledgement, sent once the frame has been read */
	uint32_t packets, bad;
} wire;
static struct { bool seen; uint32_t chip, rom, patch; } said_version;
static uint8_t packet[2 * SHUB_TL_MAX + 64], payload[SHUB_TL_MAX];

static void take_rpcs(const uint8_t *p, size_t n);

static bool
send_packet(uint16_t flags, const uint8_t *p, uint16_t size, bool reliable)
{
	struct shub_pkt k = { .seq = wire.send, .flags = flags, .payload = p, .size = size };
	size_t n;

	if (!(flags & SHUB_F_INTERNAL)) {
		if (wire.unacknowledged > 0) {
			k.flags |= SHUB_F_ACK;
			k.detail[0] = wire.received;
			wire.unacknowledged = 0;
		}
		if (reliable) {
			k.flags |= SHUB_F_RELIABLE;
			k.detail[1] = wire.send_reliable;
		}
	}
	n = shub_tl_build(packet, sizeof(packet), &k);
	wire.send++;
	return n != 0 && talk(packet, n);
}

static void
owe(uint16_t flags, uint8_t reliable)
{
	wire.owed.any = true;                   /* (a later one stands for an earlier: they name the latest) */
	wire.owed.flags = flags;
	wire.owed.reliable = reliable;
}

static bool
pay_ack(void)
{
	/* (while it goes out the hub may send what is owed another: a few of them at once, the rest with the next talk) */
	for (unsigned i = 0; i < 4 && wire.owed.any; i++) {
		struct shub_pkt k = { .seq = wire.send, .flags = (uint16_t)(SHUB_F_ACK | wire.owed.flags) };
		uint8_t bytes[48];
		size_t n;

		wire.owed.any = false;
		k.detail[0] = wire.received;
		k.detail[2] = k.detail[3] = wire.owed.reliable;
		wire.unacknowledged = 0;
		n = shub_tl_build(bytes, sizeof(bytes), &k);
		wire.send++;
		if (n == 0 || !send_frame(bytes, n)) {
			return false;
		}
	}
	return true;
}

static void
take_packet(const uint8_t *raw, size_t length)
{
	struct shub_pkt k;
	const int wrong = shub_tl_parse(raw, length, &k);

	if (wrong != SHUB_TL_OK) {
		if (wire.bad++ < 8) {
			hakios_say("hub: a packet of %zu bytes refused (%d)\n", length, wrong);
		}
		return;
	}
	wire.packets++;
	if (k.flags & SHUB_F_RELIABLE_ACK) {
		wire.acknowledged = k.detail[2];
		wire.acknowledged_any = true;
	}
	if (k.flags & SHUB_F_RELIABLE_NACK) {
		wire.refused = true;
	}
	if (k.flags & SHUB_F_INTERNAL) {
		if (k.size >= 8 && k.payload[0] == SHUB_TLI_SEQ_RESPONSE) {
			wire.send = (uint8_t)(k.payload[2] + 1);
			wire.send_reliable = (uint8_t)(k.payload[4] + 1);
			wire.received = k.payload[5];
			wire.reliable = (uint8_t)(k.payload[6] - 1);
			wire.reliable_any = true;
			wire.synced = true;
		}
		return;
	}
	wire.received = k.seq;
	if (k.flags & SHUB_F_RELIABLE) {
		const uint8_t number = k.detail[1];

		if (wire.reliable_any && number == wire.reliable) {
			owe(SHUB_F_RELIABLE_ACK, number);               /* (had already) */
			return;
		}
		if (wire.reliable_any && number != (uint8_t)(wire.reliable + 1)) {
			owe(SHUB_F_RELIABLE_NACK, wire.reliable);       /* (one between is missing) */
			return;
		}
		wire.reliable = number;
		wire.reliable_any = true;
		owe(SHUB_F_RELIABLE_ACK, number);
	} else if (k.size > 0 && ++wire.unacknowledged >= ACK_EVERY) {
		owe(0, 0);
	}
	if (k.size > 0) {
		take_rpcs(k.payload, k.size);
	}
}

static bool synced(void) { return wire.synced; }

/* The two sides' numbers made the same: a burst for the hub to find the speed by, then asked until it answers. */
static bool
agree(const char *who)
{
	uint8_t burst[36];

	memset(burst, 0x80, sizeof(burst));
	memset(&wire, 0, sizeof(wire));
	memset(&receiver, 0, sizeof(receiver));
	for (unsigned round = 0; round < SYNC_ROUNDS && !leaving; round++) {
		(void)talk(burst, sizeof(burst));
		hear(SYNC_MS, NULL);
		for (uint8_t i = 1; i <= SYNC_TRIES; i++) {
			const uint8_t ask[2] = { SHUB_TLI_SEQ_REQUEST, i };

			(void)send_packet(SHUB_F_INTERNAL | SHUB_F_IGNORE_SEQID, ask, sizeof(ask), false);
			hear(SYNC_MS, synced);
			if (wire.synced) {
				return true;
			}
		}
	}
	hakios_say("hub: %s does not answer: %llu bytes came, %u packets, %u refused, %u bytes of nothing; status %02x, HOST_REQ %u, "
	    "MCU_RESP %u, %u transfers failed\n", who, (unsigned long long)bytes_in, wire.packets, wire.bad, receiver.garbage, room, host_asks(),
	    exynos_pin_level(MCU_RESP), bus.errors);
	return false;
}

static bool
reliable_settled(void)
{
	return wire.refused || (wire.acknowledged_any && wire.acknowledged == wire.send_reliable);
}

/* A packet sent until the hub says that it has it. */
static bool
send_reliable(const uint8_t *p, uint16_t size)
{
	const uint8_t number = wire.send_reliable;
	bool taken = false;

	for (unsigned i = 0; i < RELIABLE_TRIES && !taken && !leaving; i++) {
		wire.acknowledged_any = wire.refused = false;
		if (send_packet(0, p, size, true)) {
			hear(RELIABLE_MS, reliable_settled);
			taken = wire.acknowledged_any && wire.acknowledged == number;
		}
	}
	wire.send_reliable = (uint8_t)(number + 1);
	return taken;
}

/* ---- calls ----------------------------------------------------------------------------------------------------- */

static struct shub_ssp_rx answers;
static void take_answers(void);
static void keep_calibration(const uint8_t *p, size_t at, size_t n, const char *whose);

static void
say_text(const char *what, const uint8_t *p, size_t n)
{
	char text[160];
	size_t k = 0;

	for (size_t i = 0; i < n && k + 1 < sizeof(text); i++) {
		text[k++] = p[i] >= 0x20 && p[i] < 0x7f ? (char)p[i] : '.';
	}
	text[k] = 0;
	hakios_say("hub: %s: %s\n", what, text);
}

static void
take_rpcs(const uint8_t *p, size_t n)
{
	size_t at = 0;
	uint16_t id, length;
	const uint8_t *d;

	while (shub_rpc_next(p, n, &at, &id, &d, &length) == 1) {
		if (id == SHUB_RPC_SENSOR_RSP && length >= 2 && shub_le16(d) <= length - 2) {
			shub_ssp_rx_add(&answers, d + 2, shub_le16(d));
			take_answers();
		} else if (id == SHUB_RPC_VERSION && length >= 12) {
			said_version.chip = shub_le32(d);
			said_version.rom = shub_le32(d + 4);
			said_version.patch = shub_le32(d + 8);
			said_version.seen = true;
		} else if (id == SHUB_RPC_EXCEPTION || id == SHUB_RPC_EXCEPTION_TEXT) {
			say_text("it has fallen over", d, length);
		} else if (talkative != 0 && (id == SHUB_RPC_LOG || id == SHUB_RPC_LOG2) && length >= 2) {
			say_text("it says", d + 2, length - 2u);
		}
	}
}

static bool version_seen(void) { return said_version.seen; }

static bool
ask_version(const char *who)
{
	static const uint8_t ask[2] = { SHUB_RPC_VERSION_REQ, 0 };

	said_version.seen = false;
	for (unsigned i = 0; i < 5 && !said_version.seen && !leaving; i++) {
		(void)send_reliable(ask, sizeof(ask));
		hear(250, version_seen);
	}
	if (said_version.seen) {
		hakios_say("hub: %s: chip %08x, ROM %08x, patch %08x\n", who, said_version.chip, said_version.rom, said_version.patch);
	} else {
		hakios_say("hub: %s gives no version\n", who);
	}
	return said_version.seen;
}

/* The firmware written into the hub's memory and started. */
static bool
load(void)
{
	static uint8_t body[6 + SHUB_PATCH_MAX_RECORD];
	const uint64_t start = now_us();
	const uint8_t *file, *data;
	struct shub_patch_info about;
	uint64_t size = 0;
	uint32_t address, written = 0;
	uint16_t n;
	size_t at = 0;

	file = hakios_image_file("fw", FIRMWARE, &size, NULL);
	if (file == NULL || !shub_patch_check(file, (size_t)size, &about)) {
		hakios_say("hub: fw/" FIRMWARE " %s\n", file == NULL ? "is not in the image" : "is not firmware for it");
		return false;
	}
	while (shub_patch_next(file, (size_t)size, &at, &address, &data, &n) == 1) {
		size_t k;

		shub_put32(body, address);
		body[4] = (uint8_t)n;
		body[5] = (uint8_t)(n >> 8);
		memcpy(body + 6, data, n);
		k = shub_rpc_put(payload, SHUB_RPC_WRITE_MEM, body, (uint16_t)(6 + n));
		if (!send_reliable(payload, (uint16_t)k)) {
			hakios_say("hub: piece %u of %u of its firmware (%u bytes for %08x) was not taken\n", written + 1, about.records, n, address);
			return false;
		}
		written++;
	}
	shub_put32(body, FIRMWARE_ENTRY);
	at = shub_rpc_put(payload, SHUB_RPC_START_APP, body, 4);
	(void)send_packet(0, payload, (uint16_t)at, false);
	hakios_say("hub: firmware: %u pieces, %u bytes, in %llu ms\n", written, about.bytes,
	    (unsigned long long)(now_us() - start) / 1000);
	sleep_ms(40);
	return true;
}

/* ---- Samsung's sensor protocol ---------------------------------------------------------------------------------- */

#define ANSWER_MS               400

static struct {
	uint32_t ready;                         /* "the sensors are set up", so often */
	uint32_t frames, bad;
	bool answered;
	uint16_t kind, length;
	uint8_t bytes[64];
	uint64_t found;
	uint8_t range;                          /* the accelerometer's, in g */
	uint64_t heard;                         /* the last sample came at (us) */
} hub;
static uint32_t runs[HAKIOS_MOTION_SENSORS];    /* the milliseconds each was started with, 0: off */
static uint32_t step_total;
static unsigned not_taken;                      /* a sensor's start or stop, so often */

static const struct {
	uint8_t sensor;                         /* the hub's number for it */
	const char *name;
	uint16_t ms, fast_ms;                   /* a sample every so often: for the interface; for a program that reads it */
	bool asleep;                            /* with the display off too */
} kinds[HAKIOS_MOTION_SENSORS] = {
	[HAKIOS_MOTION_ACCEL] = { SSP_ACCEL, "accelerometer", 60, 20, false },
	[HAKIOS_MOTION_GYRO] = { SSP_GYRO, "gyroscope", 20, 20, false },
	[HAKIOS_MOTION_MAG] = { SSP_MAG, "magnetometer", 20, 20, false },
	[HAKIOS_MOTION_LIGHT] = { SSP_LIGHT, "light sensor", 250, 250, false },
	[HAKIOS_MOTION_PROXIMITY] = { SSP_PROXIMITY, "proximity sensor", 100, 100, true },
	[HAKIOS_MOTION_STEPS] = { SSP_STEP_COUNTER, "step counter", 1000, 1000, true },
	[HAKIOS_MOTION_PICKUP] = { SSP_PICKUP, "pick-up gesture", 200, 200, true },
};

static void
take_sample(__unused void *context, const struct shub_sample *s)
{
	const uint8_t *d = s->data;
	uint32_t v[3] = { 0, 0, 0 }, count;
	int32_t accuracy = 3;
	unsigned k = 0;

	while (k < HAKIOS_MOTION_SENSORS && kinds[k].sensor != s->sensor) {
		k++;
	}
	hub.heard = now_us();
	switch (k) {
	case HAKIOS_MOTION_ACCEL:
		for (unsigned i = 0; i < 3; i++) {
			v[i] = shub_float((int64_t)(int16_t)shub_le16(d + 2 * i) * hub.range * SHUB_ACCEL_UNIT, SHUB_ACCEL_FRACTION);
		}
		break;
	case HAKIOS_MOTION_GYRO:
		for (unsigned i = 0; i < 3; i++) {
			v[i] = shub_float((int64_t)(int32_t)shub_le32(d + 4 * i) * SHUB_GYRO_UNIT, SHUB_GYRO_FRACTION);
		}
		break;
	case HAKIOS_MOTION_MAG:
		for (unsigned i = 0; i < 3; i++) {
			v[i] = shub_float((int64_t)(int16_t)shub_le16(d + 2 * i) * SHUB_MAG_UNIT, SHUB_MAG_FRACTION);
		}
		accuracy = d[6];
		break;
	case HAKIOS_MOTION_LIGHT:
		v[0] = shub_float(shub_le32(d), 0);
		v[1] = shub_float((int32_t)shub_le32(d + 4), 0);        /* the colour temperature */
		v[2] = shub_float(shub_le32(d + 20), 0);                /* all colours */
		hakios_als_report(shub_le32(d) > 4000000 ? 4000000000u : shub_le32(d) * 1000, "tmd4907");
		break;
	case HAKIOS_MOTION_PROXIMITY:
		v[0] = d[0] == 1;
		v[1] = shub_le16(d + 1);
		break;
	case HAKIOS_MOTION_STEPS:
		step_total += shub_le32(d);     /* (the hub says how many more) */
		v[0] = shub_float(step_total, 0);
		break;
	case HAKIOS_MOTION_PICKUP:
		v[0] = d[0];
		break;
	default:
		return;
	}
	count = hakios_motion_keep(k, s->time, v, accuracy);
	if (count <= 2) {
		char bytes[3 * 32 + 1];
		size_t n = 0;

		for (unsigned i = 0; i < s->size && i < 32; i++) {
			n += (size_t)snprintf(bytes + n, sizeof(bytes) - n, "%02x ", d[i]);
		}
		bytes[n] = 0;
		hakios_say("hub: %s, sample %u: %s\n", kinds[k].name, count, bytes);
	}
}

static void
take_text(__unused void *context, const uint8_t *p, size_t n)
{
	if (talkative != 0) {
		say_text("it says", p, MIN(n, 150));
	}
}

/* The hub's side of the protocol: answers to what was asked, and frames of samples of its own. */
static void
take_answers(void)
{
	uint16_t options;
	const uint8_t *d;
	size_t n, used;
	int what;

	while ((what = shub_ssp_rx_peek(&answers, &options, &d, &n, &used)) != SSP_RX_NONE) {
		if (what == SSP_RX_DATA) {
			struct shub_frame_counts c = { 0 };
			const int wrong = shub_ssp_frame(d, n, &c, NULL, take_sample, take_text);

			hub.frames++;
			hub.ready += c.init_done;
			keep_calibration(c.gyro_cal, 0, SSP_GYRO_CAL_BYTES, "gyroscope");
			keep_calibration(c.mag_cal, SSP_GYRO_CAL_BYTES, SSP_MAG_CAL_BYTES, "magnetometer");
			if (wrong != SSP_FRAME_OK && hub.bad++ < 8) {
				hakios_say("hub: a frame of %zu bytes not understood from byte %zu on (%02x %02x)\n", n, c.stopped_at,
				    d[c.stopped_at], c.stopped_at + 1 < n ? d[c.stopped_at + 1] : 0);
			}
		} else {
			hub.answered = true;
			hub.kind = options;
			hub.length = (uint16_t)MIN(n, sizeof(hub.bytes));
			memcpy(hub.bytes, d, hub.length);
			answers.want_read = 0;
		}
		shub_ssp_rx_consume(&answers, used);
	}
}

static bool
send_words(const uint8_t *p, uint16_t n)
{
	uint8_t body[2 + 64], call[sizeof(body) + 4];

	if (n > sizeof(body) - 2) {
		return false;
	}
	body[0] = (uint8_t)n;
	body[1] = 0;
	memcpy(body + 2, p, n);
	return send_packet(0, call, (uint16_t)shub_rpc_put(call, SHUB_RPC_SENSOR_REQ, body, (uint16_t)(n + 2)), false);
}

static bool answered(void) { return hub.answered; }

/* One question of the hub, LENGTH bytes to come into BYTES (KIND SSP_AP2HUB_READ), or to go out of it once it says so. */
static bool
ask(uint8_t what, uint16_t kind, uint8_t *bytes, uint16_t length)
{
	uint8_t head[9];

	shub_ssp_header(head, what, length, kind, 0);
	hub.answered = false;
	answers.want_read = kind == SSP_AP2HUB_READ ? length : 0;
	if (!send_words(head, sizeof(head))) {
		return false;
	}
	hear(ANSWER_MS, answered);
	if (!hub.answered || hub.kind != kind) {
		hakios_say("hub: %02x: %s\n", what, hub.answered ? "another answer" : "no answer");
		answers.want_read = 0;
		return false;
	}
	if (kind == SSP_AP2HUB_READ) {
		memcpy(bytes, hub.bytes, MIN(length, hub.length));
		return true;
	}
	return send_words(bytes, length);
}

/* our clock, by which the hub dates its samples: sent as one, no answer waited for */
static void
send_time(void)
{
	uint8_t words[9 + 8];
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	shub_ssp_header(words, SSP_CURRENT_TIMESTAMP, 8, SSP_AP2HUB_WRITE, 0);
	for (unsigned i = 0; i < 8; i++) {
		words[9 + i] = (uint8_t)(ns >> (8 * i));
	}
	(void)send_words(words, sizeof(words));
}

/*
 * What this phone's gyroscope and magnetometer are off by, found by the hub over the phone's life: the hub says it when it
 * knows better and forgets it with its power. Samsung keeps it in /efs/FactoryApp/gyro_cal_data, the gyroscope's twelve
 * bytes and the magnetometer's thirteen after them; those 25, taken from the phone's own, are fw/CALIBRATION in the image.
 * Without: the magnetometer reads the phone's own magnets with the Earth's until the phone was turned about for a while.
 */
static uint8_t calibration[SSP_GYRO_CAL_BYTES + SSP_MAG_CAL_BYTES];
static unsigned calibrations;                   /* how often the hub has said a new one */

static bool
any_byte(const uint8_t *p, size_t n)
{
	uint8_t any = 0;

	for (size_t i = 0; i < n; i++) {
		any |= p[i];
	}
	return any != 0;
}

static void
keep_calibration(const uint8_t *p, size_t at, size_t n, const char *whose)
{
	if (p != NULL && any_byte(p, n) && memcmp(calibration + at, p, n) != 0) {
		memcpy(calibration + at, p, n);
		if (calibrations++ < 20) {
			hakios_say("hub: the %s: calibrated anew\n", whose);
		}
	}
}

/* How bright the panel over the light sensor is: what it adds is taken off by the hub. Told when it changed by a tenth. */
static uint32_t panel_told;

static void
tell_panel(void)
{
	const uint32_t now = hakios_backlight_shown();
	uint8_t b[8] = { 0 };

	if (panel_told != ~0u && (now > panel_told ? now - panel_told : panel_told - now) <= panel_told / 10) {
		return;
	}
	shub_put32(b, now * 255 / 10);
	if (ask(SSP_PANEL_LIGHT, SSP_AP2HUB_WRITE, b, sizeof(b))) {
		panel_told = now;
	}
}

static bool
calibrate(void)
{
	uint64_t size = 0;
	const uint8_t *file = hakios_image_file("fw", CALIBRATION, &size, NULL);
	bool told = true;

	if (!any_byte(calibration, sizeof(calibration)) && file != NULL && size >= sizeof(calibration)) {
		memcpy(calibration, file, sizeof(calibration));
	}
	if ((hub.found >> SSP_GYRO & 1) && any_byte(calibration, SSP_GYRO_CAL_BYTES)) {
		told &= ask(SSP_GYRO_CAL, SSP_AP2HUB_WRITE, calibration, SSP_GYRO_CAL_BYTES);
	}
	if (file != NULL && size >= sizeof(calibration) + LIGHT_CAL_BYTES) {
		uint8_t light[LIGHT_CAL_BYTES];

		for (unsigned i = 0; i < LIGHT_CAL_BYTES; i += 4) {
			const uint32_t v = shub_le32(file + sizeof(calibration) + i);

			shub_put32(light + i, v >= 100 && v <= 400 ? v : 0);
		}
		told &= ask(SSP_LIGHT_CAL, SSP_AP2HUB_WRITE, light, sizeof(light));
	}
	if ((hub.found >> SSP_MAG & 1) && any_byte(calibration + SSP_GYRO_CAL_BYTES, SSP_MAG_CAL_BYTES)) {
		told &= ask(SSP_MAG_CAL, SSP_AP2HUB_WRITE, calibration + SSP_GYRO_CAL_BYTES, SSP_MAG_CAL_BYTES);
	}
	hakios_say("hub: calibration: %s\n", !any_byte(calibration, sizeof(calibration)) ? "none kept" : told ? "given to it" : "not taken");
	return told;
}

static bool ready(void) { return hub.ready != 0; }

/* What Samsung's initialize_mcu() tells the hub of the phone it is in, and what sensors it has found. */
static bool
set_up(void)
{
	uint8_t b[32] = { 0 };
	bool told = true;

	hear(1000, ready);
	for (unsigned i = 0; i < 3 && b[0] != SSP_WHOAMI_ANSWER; i++) {
		(void)ask(SSP_WHOAMI, SSP_AP2HUB_READ, b, 1);
	}
	if (b[0] != SSP_WHOAMI_ANSWER) {
		hakios_say("hub: its sensor program does not answer (%02x)\n", b[0]);
		return false;
	}
	b[0] = PHONE_TYPE;
	b[1] = (uint8_t)revision;
	told &= ask(SSP_AP_INFORMATION, SSP_AP2HUB_WRITE, b, 2);
	b[0] = b[1] = MOTION_POSITION;
	b[2] = MAGNETIC_POSITION;
	told &= ask(SSP_SENSOR_FORMATION, SSP_AP2HUB_WRITE, b, 3);
	b[0] = GLASS_TYPE;
	told &= ask(SSP_GLASS_TYPE, SSP_AP2HUB_WRITE, b, 1);
	if (!ask(SSP_SENSOR_SCANNING, SSP_AP2HUB_READ, b, 8)) {
		return false;
	}
	hub.found = shub_le32(b) | (uint64_t)shub_le32(b + 4) << 32;
	if (hub.found >> SSP_MAG & 1) {
		memcpy(b, magnetic_matrix, sizeof(magnetic_matrix));
		told &= ask(SSP_MAG_MATRIX, SSP_AP2HUB_WRITE, b, sizeof(magnetic_matrix));
	}
	told &= calibrate();
	shub_put32(b, PANEL_TYPE);
	told &= ask(SSP_PANEL_TYPE, SSP_AP2HUB_WRITE, b, 4);
	panel_told = ~0u;
	tell_panel();
	hub.range = ask(SSP_GET_ACCEL_RANGE, SSP_AP2HUB_READ, b, 1) && b[0] != 0 ? b[0] : 8;
	memset(b, 0, 8);
	if ((hub.found >> SSP_PROXIMITY & 1) && ask(SSP_PROX_THRESHOLDS, SSP_AP2HUB_READ, b, 8) &&
	    (shub_le32(b) | shub_le32(b + 4)) == 0) {
		/* (none in the chip: those Samsung's driver starts with) */
		static const uint8_t thresholds[8] = { 2400 >> 8, 2400 & 255, 1600 >> 8, 1600 & 255, 16368 >> 8, 16368 & 255, 1000 >> 8, 1000 & 255 };

		memcpy(b, thresholds, sizeof(thresholds));
		told &= ask(SSP_SET_PROX_THRESHOLDS, SSP_AP2HUB_WRITE, b, sizeof(thresholds));
	}
	memset(b, 0, 4);
	(void)ask(SSP_FIRMWARE_REV, SSP_AP2HUB_READ, b, 4);
	send_time();
	for (unsigned s = 0; s < HAKIOS_MOTION_SENSORS; s++) {
		if (hub.found >> kinds[s].sensor & 1) {
			hakios_motion_has(s);
		}
	}
	hakios_say("hub: sensors %016llx, firmware %u, the accelerometer to %u g%s\n", (unsigned long long)hub.found, shub_le32(b), hub.range,
	    told ? "" : "; not all it was told was taken");
	return hub.found != 0;
}

/* ---- what streams ------------------------------------------------------------------------------------------------ */

/* Sensor S every MS from now on, or no more (0). */
static void
stream(unsigned s, uint32_t ms)
{
	uint8_t b[10] = { kinds[s].sensor };
	bool ok;

	shub_put32(b + 1, ms != 0 ? ms : runs[s]);
	if (ms != 0) {
		ok = ask(runs[s] == 0 ? SSP_SENSOR_ADD : SSP_CHANGE_DELAY, SSP_AP2HUB_WRITE, b, 10);
	} else {
		ok = ask(SSP_SENSOR_REMOVE, SSP_AP2HUB_WRITE, b, 5);
	}
	if (!ok) {
		not_taken++;
		hakios_say("hub: %s: not %s\n", kinds[s].name, ms != 0 ? "started" : "stopped");
		return;                         /* (asked again with the next look) */
	}
	runs[s] = ms;
	hakios_motion_streams(1u << s, ms != 0, ms != 0 ? shub_float((1000ll << 20) / ms, 20) : 0);
}

static bool display_was_on;

static bool
something_changed(void)
{
	const uint32_t light = hakios_backlight_shown();

	return poked || hakios_backlight_display_on() != display_was_on ||
	    (light > panel_told ? light - panel_told : panel_told - light) > panel_told / 10;
}

static void
follow_wanted(void)
{
	uint32_t want;

	poked = false;
	tell_panel();
	want = hakios_motion_wanted();
	display_was_on = hakios_backlight_display_on();
	for (unsigned s = 0; s < HAKIOS_MOTION_SENSORS && !leaving; s++) {
		const bool fast = (want & HAKIOS_MOTION_FAST(1u << s)) != 0;
		const bool on = (want >> s & 1) && (hub.found >> kinds[s].sensor & 1) && (display_was_on || kinds[s].asleep || fast);
		const uint32_t ms = !on ? 0 : fast ? kinds[s].fast_ms : kinds[s].ms;

		if (ms != runs[s]) {
			stream(s, ms);
		}
	}
}

#define LOOK_MS                 500
#define SILENT_US               10000000u       /* with the accelerometer running */
#define NOT_TAKEN_MOST          5
#define TIME_EVERY_US           60000000u

/* Until the run's end, or the hub falls silent. */
static void
serve(void)
{
	uint64_t timed = now_us();

	hub.heard = now_us();
	serving = true;
	while (!leaving) {
		follow_wanted();
		if (runs[HAKIOS_MOTION_ACCEL] == 0) {
			hub.heard = now_us();
		}
		if (not_taken >= NOT_TAKEN_MOST || now_us() - hub.heard > SILENT_US) {
			hakios_say("hub: it no longer %s (%u frames so far, %u interrupts, HOST_REQ %u): started again\n",
			    not_taken >= NOT_TAKEN_MOST ? "does as it is told" : "says anything", hub.frames, rings, host_asks());
			break;
		}
		if (now_us() - timed > TIME_EVERY_US) {
			timed = now_us();
			send_time();
		}
		hear(LOOK_MS, something_changed);
	}
	serving = false;
}

/* ---- power -------------------------------------------------------------------------------------------------------- */

static bool
look(void)
{
	const vm_offset_t top = ml_io_map(CLOCKS_TOP, 0x4000);
	uint32_t supply = 0, gate;

	if (!exynos_pins_map() || !spi_map(&bus) || top == 0) {
		return false;
	}
	(void)hakios_exynos_power_read(EXYNOS_POWER_LDO21, &supply);
	gate = rd(top + TOP_PERIC0_GATE);
	hakios_say("hub: supply %02x; clocks: gate %x, source %x, divider %x, gates %x %x %x, request %x; pins: MCU_REQ %x/%u, MCU_RESP %x/%u, "
	    "HOST_REQ %x/%u, AP_SLEEP %x/%u, NSTDBY %x/%u\n", supply, gate, rd(bus.clocks + bus.source), rd(bus.clocks + bus.divider),
	    rd(bus.clocks + bus.gates[0]), rd(bus.clocks + bus.gates[1]), rd(bus.clocks + bus.gates[2]), rd(bus.clocks + bus.request),
	    exynos_pin_field(MCU_REQ, BANK_FUNCTION), exynos_pin_level(MCU_REQ), exynos_pin_field(MCU_RESP, BANK_FUNCTION),
	    exynos_pin_level(MCU_RESP), exynos_pin_field(HOST_REQ, BANK_FUNCTION), exynos_pin_level(HOST_REQ),
	    exynos_pin_field(AP_SLEEP, BANK_FUNCTION), exynos_pin_level(AP_SLEEP), exynos_pin_field(NSTDBY, BANK_FUNCTION),
	    exynos_pin_level(NSTDBY));
	if ((gate & SPI_GATE_BY_HAND) && !(gate & SPI_GATE_OPEN)) {
		hakios_say("hub: the block its SPI is in has no clock: left alone\n");
		return false;
	}
	return true;
}

static bool
supply_on(void)
{
	uint32_t is;

	if (!hakios_exynos_power_read(EXYNOS_POWER_LDO21, &is)) {
		hakios_say("hub: the power chip does not answer\n");
		return false;
	}
	if ((is & EXYNOS_POWER_LDO_ON) == EXYNOS_POWER_LDO_ON) {
		return true;
	}
	/* (1.8 V, the one voltage the device tree allows it: 0.7 V and 44 steps) */
	if (!hakios_exynos_power_write(EXYNOS_POWER_LDO21, EXYNOS_POWER_LDO_ON | 44) ||
	    !hakios_exynos_power_read(EXYNOS_POWER_LDO21, &is) || (is & EXYNOS_POWER_LDO_ON) != EXYNOS_POWER_LDO_ON) {
		hakios_say("hub: its supply does not come on (%02x)\n", is);
		return false;
	}
	sleep_ms(20);
	return true;
}

static bool
power_on(void)
{
	bool turn;

	if (!supply_on()) {
		return false;
	}
	spi_on(&bus);
	turn = exynos_bank_take(200000);        /* (the bank's pins 2 and 3 are s2mpb02.c's) */
	for (unsigned i = 0; i < 4; i++) {
		exynos_pin_set_field(SPI_PIN(i), BANK_PULL, 0);
		exynos_pin_function(SPI_PIN(i), SPI_FUNCTION);
	}
	if (turn) {
		exynos_bank_release();
	}
	exynos_pin_set_field(MCU_RESP, BANK_PULL, 0);
	exynos_pin_function(MCU_RESP, PIN_INPUT);
	exynos_pin_set_field(HOST_REQ, BANK_PULL, PULL_DOWN);
	exynos_pin_drive(MCU_REQ, false);
	exynos_pin_drive(AP_SLEEP, true);
	exynos_pin_drive(NSTDBY, false);
	powered = true;
	sleep_ms(20);
	rings_attach();
	exynos_pin_drive(NSTDBY, true);
	sleep_ms(50);
	return true;
}

static void
power_off(void)
{
	if (powered) {
		powered = false;
		exynos_pin_drive(NSTDBY, false);
		exynos_pin_drive(MCU_REQ, false);
	}
}

/* From nothing to samples, or to where hub=N stops; true: it went through. */
static bool
start(void)
{
	memset(&hub, 0, sizeof(hub));
	memset(&answers, 0, sizeof(answers));
	memset(runs, 0, sizeof(runs));
	not_taken = 0;
	hakios_motion_streams(HAKIOS_MOTION_ALL, false, 0);
	return power_on() &&
	       (steps < 3 || (agree("its ROM") && ask_version("its ROM"))) &&
	       (steps < 4 || (load() && agree("its firmware") && ask_version("its firmware"))) &&
	       (steps < 5 || set_up());
}

#define STARTS                  4               /* in a row that come to nothing */
#define GOOD_RUN_US             300000000u
#define THREAD_PRIORITY         31
#define START_AFTER_MS          6000            /* (Darwin's first programs first: the interface needs the processors more) */

static void
hub_thread(__unused void *argument, __unused wait_result_t result)
{
	if (look() && steps >= 2) {
		sleep_ms(START_AFTER_MS);
		hakios_motion_tell(poke);
		for (unsigned tries = 0; tries < STARTS && !leaving; tries++) {
			const uint64_t begun = now_us();
			const bool ok = start();

			if (ok && steps >= 6) {
				serve();
			}
			if (now_us() - begun > GOOD_RUN_US) {
				tries = 0;
			}
			if (leaving || (ok && steps < 6)) {
				break;          /* (left as it is, for a look at it) */
			}
			power_off();
			sleep_ms(1000);
		}
		if (!powered && !leaving) {
			hakios_say("hub: no sensors in this run\n");
		}
	}
	thread_terminate(current_thread());
}

void
hakios_bcm4775_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sensors", &on, sizeof(on)) || on == 0) {
		return;
	}
	PE_parse_boot_argn("hub", &steps, sizeof(steps));
	PE_parse_boot_argn("hub_log", &talkative, sizeof(talkative));
	PE_parse_boot_argn("hub_rev", &revision, sizeof(revision));
	hakios_motion_field_calibrated();       /* (the hub's: Darwin's own calibrator on top of it finds what is not there) */
	if (steps != 0 && kernel_thread_start_priority(hub_thread, NULL, THREAD_PRIORITY, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios sensors");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c): interrupts off, one processor. The hub into standby; no message waited for. */
void
hakios_bcm4775_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	if (attached) {
		wr(EINT_MASK, rd(EINT_MASK) | 1u << PIN_OF(HOST_REQ));
	}
	power_off();
}
