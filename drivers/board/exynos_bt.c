/*
 * Bluetooth of an Exynos 990 Galaxy: the BCM4375's other half (its Wi-Fi is on PCIe, board/bcm4375.c), an HCI controller
 * on a UART, brought up here and handed to the side Darwin talks to (board/bt_host.c). Boot-arg bt=1.
 *
 *   the UART        0x10840000, 256 bytes of FIFO each way, SPI 416; its serial engine is told to be a UART in PERIC1's
 *                   system registers, and to keep asking for its clock: without that nothing is received
 *   its pins        gpq0-0 in, -1 out, -3 "may I send" (the UART heeds it); -2, "you may send", is held low by hand: this
 *                   UART's own flow control does not drive it
 *   the chip        enabled by gpm16-0; gpg1-1 high keeps it awake (0xfc27 tells it not to sleep at all)
 *
 * It starts at 115200 baud, takes the phone's patch (fw/bcm4375B1_semco.hcd, records of ready-made commands) at the fast
 * rate, starts again from the patched code at 115200, and is given Darwin's address.
 *
 * What comes in is taken by the interrupt itself -- at 3 Mbaud the FIFO is full in 0.85 ms -- and cut into packets there:
 * the reader is woken for whole ones only. The controller's ACL buffers are counted here: bluetoothd sends a headphone's
 * sound faster than the chip lets go of it, and its firmware dies when it has more than it said it holds.
 *
 * The iOS 16 port of these phones found all of this out (redwood_exynos_bt.c, APSL-2.0: NOTICE.md); the UART is as
 * Samsung's serial driver names it (facts), the vendor commands as Broadcom's published firmware loader has them.
 *
 *   bt=1            on
 *   bt_baud=N       the fast rate (3000000)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/board/bt.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "exynos_pins.h"

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);

#define UART                    0x10840000ull
#define UART_INTID              (416 + 32)
#define UART_LINE               0x00            /* 3: eight bits, no parity, one stop bit */
#define UART_CONTROL            0x04
#define UART_FIFOS              0x08
#define FIFOS_CLEAR             (3u << 1)
#define UART_MODEM              0x0c            /* 4: send only while the other side lets us */
#define UART_STATUS             0x10
#define STATUS_ALL_SENT         (1u << 2)
#define UART_ERRORS             0x14            /* 0: the FIFO ran over; read, it is forgotten */
#define UART_COUNTS             0x18            /* in: 7-0, full 8; out: 23-16, full 24 */
#define UART_OUT                0x20
#define UART_IN                 0x24
#define UART_DIVIDER            0x28
#define UART_FRACTION           0x2c            /* sixteenths */
#define UART_PENDING            0x30
#define UART_MASK               0x38
#define INTERRUPT_IN            (1u << 0)
#define INTERRUPT_ERROR         (1u << 1)
#define ENGINE_RESET            0xc4
#define ENGINE_CLOCK            0xc8            /* 1: asked for all the time */
#define FIFO_BYTES              256u

#define ENGINE_KIND             0x10721000ull   /* 1: a UART */
#define CLOCKS                  0x10700000ull
#define CLOCK_FROM              0x0610          /* 4: PERIC1's 400 MHz, not the crystal */
#define CLOCK_DIVIDER           0x1800

#define PIN_IN                  EXYNOS_PIN(PINS_ALIVE, 0xa0, 0)
#define PIN_OUT                 EXYNOS_PIN(PINS_ALIVE, 0xa0, 1)
#define PIN_YOU_MAY             EXYNOS_PIN(PINS_ALIVE, 0xa0, 2)
#define PIN_MAY_I               EXYNOS_PIN(PINS_ALIVE, 0xa0, 3)
#define PIN_ENABLE              EXYNOS_PIN(PINS_CMGP, 0x200, 0)
#define PIN_AWAKE               EXYNOS_PIN(PINS_PERIC1, 0xc0, 1)

#define SLOW                    115200u
#define WIFI_FIRST_MS           10000           /* how long the chip's other half is waited for */
#define FIRMWARE                "bcm4375B1_semco.hcd"
#define RING                    65536u          /* a power of two */

#define H4_COMMAND              1
#define H4_ACL                  2
#define H4_SCO                  3
#define H4_EVENT                4
#define EVENT_COMMAND_COMPLETE  0x0e
#define EVENT_COMMAND_STATUS    0x0f
#define EVENT_PACKETS_COMPLETE  0x13
#define HCI_RESET               0x0c03
#define HCI_READ_VERSION        0x1001
#define HCI_READ_BUFFERS        0x1005
#define VENDOR_ADDRESS          0xfc01
#define VENDOR_RATE             0xfc18
#define VENDOR_SLEEP            0xfc27
#define VENDOR_TAKE_PATCH       0xfc2e
#define VENDOR_START_PATCH      0xfc4e

static vm_offset_t uart, clocks, engine;
static uint32_t clock_hz, fast = 3000000, rate;
static volatile bool leaving, up;

static LCK_GRP_DECLARE(bt_group, "exynos_bt");
static LCK_SPIN_DECLARE(in_lock, &bt_group);    /* the ring's writer: the interrupt, or the reader's own look */
static uint8_t ring[RING];
static volatile uint32_t ring_in, ring_out;     /* in: the end of the last whole packet */
static volatile uint32_t packets;               /* whole ones in the ring */
static volatile bool kicked;
static int waiting;
static uint32_t overruns, lost, stray;

/* the packet that is coming in */
static struct {
	uint32_t at;            /* where in the ring it goes on */
	uint32_t got, wants;    /* its bytes, of how many (the header's own while that is not whole) */
	uint8_t head[12];       /* its first bytes */
	bool skipped;           /* the ring has no room for it */
} coming;

/* the controller's buffers for ACL packets: how many it said it has, how many are with it */
static volatile int32_t acl_most, acl_there;
static uint32_t acl_waited, acl_given_up;

/* ---- what comes in --------------------------------------------------------------------------------------------- */

static uint32_t
header_of(uint8_t type)
{
	return type == H4_EVENT ? 3 : type == H4_ACL ? 5 : type == H4_SCO ? 4 : 0;
}

/* A whole packet's part in the count of the ACL buffers. */
static void
packet_came(const uint8_t *p, uint32_t length)
{
	if (p[0] != H4_EVENT) {
		return;
	}
	if (p[1] == EVENT_COMMAND_COMPLETE && length >= 14 && p[4] == (HCI_READ_BUFFERS & 0xff) && p[5] == HCI_READ_BUFFERS >> 8 && p[6] == 0) {
		acl_most = p[10] | p[11] << 8;
		acl_there = 0;
	} else if (p[1] == EVENT_COMMAND_COMPLETE && length >= 7 && p[4] == (HCI_RESET & 0xff) && p[5] == HCI_RESET >> 8) {
		acl_there = 0;
	}
}

/* One byte of the stream. A byte that begins no packet is thrown away: after an overrun that is how the stream is found again. */
static void
byte_came(uint8_t c)
{
	if (coming.got == 0) {
		coming.wants = header_of(c);
		coming.at = ring_in;
		coming.skipped = false;
		if (coming.wants == 0) {
			stray++;
			return;
		}
	}
	if (coming.at - ring_out < RING) {
		ring[coming.at++ % RING] = c;
	} else {
		coming.skipped = true;
	}
	if (coming.got < sizeof(coming.head)) {
		coming.head[coming.got] = c;
	}
	coming.got++;
	if (coming.got == header_of(coming.head[0])) {
		coming.wants += coming.head[0] == H4_EVENT ? coming.head[2] : coming.head[0] == H4_SCO ? coming.head[3] :
		    (uint32_t)(coming.head[3] | coming.head[4] << 8);
	}
	/* Number Of Completed Packets: how many handles, then a handle and a count each */
	if (coming.head[0] == H4_EVENT && coming.head[1] == EVENT_PACKETS_COMPLETE && coming.got > 5) {
		static uint8_t low;
		const uint32_t of = (coming.got - 5) % 4;

		if (of == 2) {
			low = c;
		} else if (of == 3) {
			const int32_t back = low | c << 8;

			acl_there = acl_there > back ? acl_there - back : 0;
		}
	}
	if (coming.got < coming.wants) {
		return;
	}
	packet_came(coming.head, coming.got);
	if (coming.skipped) {
		lost++;
	} else {
		__atomic_store_n(&ring_in, coming.at, __ATOMIC_RELEASE);
		__atomic_add_fetch(&packets, 1, __ATOMIC_RELEASE);
	}
	coming.got = 0;
}

static void
drain(void)
{
	const boolean_t were = ml_set_interrupts_enabled(FALSE);
	uint32_t counts;

	lck_spin_lock(&in_lock);
	while (((counts = rd(uart + UART_COUNTS)) & 0x1ff) != 0) {
		for (uint32_t n = (counts & 1u << 8) != 0 ? FIFO_BYTES : counts & 0xff; n != 0; n--) {
			byte_came((uint8_t)rd(uart + UART_IN));
		}
	}
	overruns += rd(uart + UART_ERRORS) & 1;
	lck_spin_unlock(&in_lock);
	ml_set_interrupts_enabled(were);
}

static void
uart_rings(__unused void *context, __unused uint32_t intid)
{
	drain();
	wr(uart + UART_PENDING, INTERRUPT_IN | INTERRUPT_ERROR);
	thread_wakeup((event_t)&waiting);
}

/* The next whole packet, waited for WAIT_MS at most, or until kicked. */
static int
receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	const uint64_t until = now_us() + wait_ms * 1000ull;
	uint32_t length, out = ring_out;

	for (;;) {
		drain();                        /* (what the interrupt has not rung for yet) */
		if (__atomic_load_n(&packets, __ATOMIC_ACQUIRE) != 0) {
			break;
		}
		assert_wait_timeout((event_t)&waiting, THREAD_UNINT, MIN(wait_ms, 100), NSEC_PER_MSEC);
		if (wait_ms == 0 || leaving || __atomic_exchange_n(&kicked, false, __ATOMIC_ACQ_REL) || now_us() >= until) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return 0;
		}
		if (__atomic_load_n(&packets, __ATOMIC_ACQUIRE) != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	length = header_of(ring[out % RING]);
	length += length == 3 ? ring[(out + 2) % RING] : length == 4 ? ring[(out + 3) % RING] :
	    (uint32_t)(ring[(out + 3) % RING] | ring[(out + 4) % RING] << 8);
	for (uint32_t i = 0; i < length && i < room; i++) {
		h4[i] = ring[(out + i) % RING];
	}
	__atomic_store_n(&ring_out, out + length, __ATOMIC_RELEASE);
	__atomic_sub_fetch(&packets, 1, __ATOMIC_RELEASE);
	return length <= room ? (int)length : -EMSGSIZE;
}

static void
kick(void)
{
	__atomic_store_n(&kicked, true, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&waiting);
}

/* ---- what goes out --------------------------------------------------------------------------------------------- */

static int
put(const uint8_t *bytes, unsigned length)
{
	uint64_t moved = now_us();

	while (length != 0) {
		/* (how many and whether it is full in one look: a full FIFO counts zero) */
		const uint32_t counts = rd(uart + UART_COUNTS);
		uint32_t room = (counts & 1u << 24) != 0 ? 0 : FIFO_BYTES - (counts >> 16 & 0xff);

		if (room == 0) {
			if (now_us() - moved > 1000000 || leaving) {
				return EIO;             /* (the chip has not let us for a second) */
			}
			sleep_us(200);
			continue;
		}
		for (moved = now_us(); room != 0 && length != 0; room--, length--) {
			wr(uart + UART_OUT, *bytes++);
		}
	}
	return 0;
}

static int
send(const uint8_t *h4, unsigned length)
{
	if (h4[0] == H4_ACL && acl_most != 0) {
		acl_waited += acl_there >= acl_most;
		for (unsigned waited = 0; acl_there >= acl_most; waited++) {
			drain();
			if (waited == 1000) {           /* (its word of some was lost: counted afresh) */
				acl_given_up++;
				acl_there = 0;
				break;
			}
			if (acl_there >= acl_most) {
				sleep_ms(1);
			}
		}
		__atomic_add_fetch(&acl_there, 1, __ATOMIC_ACQ_REL);
	}
	return put(h4, length);
}

/* ---- the UART -------------------------------------------------------------------------------------------------- */

static void
rate_set(uint32_t baud)
{
	uint32_t sixteenths = clock_hz / baud;

	/* the nearer of the two dividers around it; what is still going out goes at the rate it began with */
	if (clock_hz / sixteenths - baud > baud - clock_hz / (sixteenths + 1)) {
		sixteenths++;
	}
	for (unsigned waited = 0; (rd(uart + UART_STATUS) & STATUS_ALL_SENT) == 0 && waited < 100000; waited += 10) {
		spin_us(10);
	}
	wr(uart + UART_DIVIDER, sixteenths / 16 - 1);
	wr(uart + UART_FRACTION, sixteenths & 15);
	rate = baud;
}

static void
fifos_clear(void)
{
	const boolean_t were = ml_set_interrupts_enabled(FALSE);

	lck_spin_lock(&in_lock);
	wr(uart + UART_FIFOS, rd(uart + UART_FIFOS) | FIFOS_CLEAR);
	for (unsigned waited = 0; (rd(uart + UART_FIFOS) & FIFOS_CLEAR) != 0 && waited < 1000; waited++) {
		spin_us(1);
	}
	bzero(&coming, sizeof(coming));
	ring_out = ring_in;
	packets = 0;
	lck_spin_unlock(&in_lock);
	ml_set_interrupts_enabled(were);
}

static void
uart_up(void)
{
	static const uint16_t gates[] = { 0x2008, 0x203c, 0x2058 };

	for (unsigned i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
		wr(clocks + gates[i], rd(clocks + gates[i]) | 3u << 20);        /* running, by our word and not by itself */
	}
	clock_hz = ((rd(clocks + CLOCK_FROM) & 1u << 4) != 0 ? 400000000 : 26000000) / ((rd(clocks + CLOCK_DIVIDER) & 0xf) + 1);
	wr(engine, 1);
	wr(uart + ENGINE_RESET, 1);
	spin_us(1);
	wr(uart + ENGINE_RESET, 0);
	spin_us(1);
	wr(uart + ENGINE_CLOCK, 1u << 1);
	exynos_pin_function(PIN_IN, 2);
	exynos_pin_function(PIN_OUT, 2);
	exynos_pin_function(PIN_MAY_I, 2);
	exynos_pin_drive(PIN_YOU_MAY, false);
	exynos_pin_set_field(PIN_IN, BANK_PULL, 3);
	exynos_pin_set_field(PIN_MAY_I, BANK_PULL, 3);
	wr(uart + UART_MASK, 0xf);
	wr(uart + UART_PENDING, 0xf);
	wr(uart + UART_LINE, 3);
	/* both ways by the processor; it rings for 32 bytes, for fewer after a pause of 8 of them, and for errors, as a level */
	wr(uart + UART_CONTROL, 1u << 0 | 1u << 2 | 1u << 6 | 1u << 7 | 1u << 8 | 1u << 9 | 3u << 12);
	wr(uart + UART_FIFOS, 1u << 0 | 4u << 4 | 1u << 8);
	fifos_clear();
	wr(uart + UART_MODEM, 1u << 4);
	rate_set(SLOW);
}

/* ---- the chip ------------------------------------------------------------------------------------------------- */

/* A command and the controller's word on it: 0 when it is done, its status, or -1 when none came. */
static int
command(uint16_t what, const uint8_t *parameters, uint8_t length, uint8_t *answer, unsigned room, unsigned wait_ms)
{
	static uint8_t packet[4 + 255], event[1024 + 8];
	const uint64_t until = now_us() + wait_ms * 1000ull;

	packet[0] = H4_COMMAND;
	packet[1] = (uint8_t)what;
	packet[2] = (uint8_t)(what >> 8);
	packet[3] = length;
	memcpy(packet + 4, parameters, length);
	if (put(packet, 4u + length) != 0) {
		return -1;
	}
	while (now_us() < until && !leaving) {
		const int n = receive(event, sizeof(event), 20);

		if (n >= 7 && event[0] == H4_EVENT && event[1] == EVENT_COMMAND_COMPLETE && (event[4] | event[5] << 8) == what) {
			for (unsigned i = 0; i < room; i++) {
				answer[i] = 7 + i < (unsigned)n ? event[7 + i] : 0;
			}
			return event[6];
		}
		if (n >= 7 && event[0] == H4_EVENT && event[1] == EVENT_COMMAND_STATUS && (event[5] | event[6] << 8) == what && event[3] != 0) {
			return event[3];
		}
	}
	return -1;
}

static bool
faster(void)
{
	const uint8_t to[6] = { 0, 0, (uint8_t)fast, (uint8_t)(fast >> 8), (uint8_t)(fast >> 16), (uint8_t)(fast >> 24) };

	if (command(VENDOR_RATE, to, sizeof(to), NULL, 0, 500) != 0) {
		return false;
	}
	rate_set(fast);
	sleep_ms(10);
	return true;
}

/* The phone's patch: each record a command, the last of them the patched code's start. */
static bool
patch(const uint8_t *file, uint64_t size)
{
	uint32_t records = 0;
	int status = command(VENDOR_TAKE_PATCH, NULL, 0, NULL, 0, 1000);

	if (status != 0) {
		hakios_say("bt: the chip does not take a patch: %d\n", status);
		return false;
	}
	sleep_ms(50);
	for (uint64_t at = 0; at + 3 <= size && at + 3 + file[at + 2] <= size; at += 3u + file[at + 2], records++) {
		const uint16_t what = (uint16_t)(file[at] | file[at + 1] << 8);

		status = command(what, file + at + 3, file[at + 2], NULL, 0, what == VENDOR_START_PATCH ? 50 : 1000);
		if (what == VENDOR_START_PATCH) {
			break;                          /* (it may start before it says so) */
		}
		if (status != 0) {
			hakios_say("bt: the patch's record %u, %#x: %d\n", records, what, status);
			return false;
		}
	}
	sleep_ms(250);
	rate_set(SLOW);
	fifos_clear();
	status = command(HCI_RESET, NULL, 0, NULL, 0, 1000);
	hakios_say("bt: %s: %u records taken; the patched chip %s\n", FIRMWARE, records, status == 0 ? "answers" : "DOES NOT ANSWER");
	return status == 0;
}

/* Darwin's address for it: the loader's, which is MobileGestalt's too */
static bool
address_of(uint8_t address[6])
{
	DTEntry chosen;
	void const *value;
	unsigned size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) != kSuccess || size < 6) {
		return false;
	}
	for (unsigned i = 0; i < 6; i++) {
		address[i] = ((const uint8_t *)value)[5 - i];   /* (HCI has the last byte first) */
	}
	return true;
}

extern bool hakios_bcm4375_settled(void);

static bool
chip_up(void)
{
	static const uint8_t awake[12];
	uint64_t size = 0;
	const uint8_t *file = hakios_image_file("fw", FIRMWARE, &size, NULL);
	uint8_t version[8] = { 0 }, address[6];
	int status;

	if (file == NULL) {
		hakios_say("bt: no fw/%s in the image: no Bluetooth\n", FIRMWARE);
		return false;
	}
	exynos_pin_drive(PIN_AWAKE, true);
	exynos_pin_drive(PIN_ENABLE, false);
	sleep_ms(100);
	rate_set(SLOW);
	exynos_pin_drive(PIN_ENABLE, true);
	sleep_ms(150);
	fifos_clear();
	status = command(HCI_RESET, NULL, 0, NULL, 0, 1000);
	if (status != 0) {
		hakios_say("bt: the chip does not answer: %d; UART %#x, errors %#x, %u bytes of no packet\n", status, rd(uart + UART_COUNTS),
		    rd(uart + UART_ERRORS), stray);
		return false;
	}
	(void)faster();
	if (!patch(file, size)) {
		return false;
	}
	(void)faster();
	(void)command(VENDOR_SLEEP, awake, sizeof(awake), NULL, 0, 500);
	status = address_of(address) ? command(VENDOR_ADDRESS, address, sizeof(address), NULL, 0, 500) : -1;
	if (status != 0) {
		hakios_say("bt: its address is not taken: %d\n", status);
	}
	if (command(HCI_READ_VERSION, NULL, 0, version, sizeof(version), 500) != 0) {
		return false;
	}
	hakios_say("bt: a BCM4375, HCI %u revision %#x, manufacturer %u, at %u baud (%u Hz)\n", version[0], version[1] | version[2] << 8,
	    version[4] | version[5] << 8, rate, clock_hz);
	return true;
}

static const struct board_bt_controller bcm4375 = { .name = "the BCM4375", .send = send, .receive = receive, .kick = kick };

static void
bt_thread(__unused void *parameter, __unused wait_result_t result)
{
	int error;

	board_bt_state = 1;
	uart_up();
	if (gic_v3_spi_attach(UART_INTID, false, uart_rings, NULL) != KERN_SUCCESS) {
		hakios_say("bt: its interrupt cannot be had\n");
		board_bt_state = -1;
		return;
	}
	wr(uart + UART_MASK, 0xf & ~(INTERRUPT_IN | INTERRUPT_ERROR));
	/* (one chip: its Wi-Fi half first, see hakios_bcm4375_settled()) */
	for (unsigned waited = 0; !hakios_bcm4375_settled() && waited < WIFI_FIRST_MS && !leaving; waited += 20) {
		sleep_ms(20);
	}
	for (unsigned tried = 0; !up && tried < 3 && !leaving; tried++) {
		up = chip_up();
	}
	error = up ? board_bt_start(&bcm4375) : ENXIO;
	board_bt_state = error == 0 ? 2 : -1;
	if (error != 0) {
		wr(uart + UART_MASK, 0xf);
		exynos_pin_drive(PIN_ENABLE, false);
		hakios_say("bt: NO BLUETOOTH: %d\n", error);
	}
}

void
hakios_exynos_bt_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("bt", &on, sizeof(on)) || on == 0) {
		return;
	}
	PE_parse_boot_argn("bt_baud", &fast, sizeof(fast));
	uart = ml_io_map(UART, 0x1000);
	engine = ml_io_map(ENGINE_KIND, 0x1000);
	clocks = ml_io_map(CLOCKS, 0x4000);
	if (!exynos_pins_map()) {
		return;
	}
	if (kernel_thread_start_priority((thread_continue_t)bt_thread, NULL, 80, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios bluetooth");
		thread_deallocate(thread);
	}
}

/* On a run's way out: the chip off, the UART silent. */
void
hakios_exynos_bt_quiesce(void)
{
	if (uart == 0) {
		return;
	}
	leaving = true;
	wr(uart + UART_MASK, 0xf);
	exynos_pin_drive(PIN_ENABLE, false);
}
