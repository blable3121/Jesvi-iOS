/*
 * Headphones in the USB port of an Exynos 990 Galaxy: Darwin's sound goes to them while they are in.
 *
 *   headphones=1          they are looked for (this phone has no other port for them)
 *   headphones_below=N    how far under the loudest they play at Darwin's full volume, in eighths of a dB (48)
 *
 * The port's own chip (max77705.c) says when a device is plugged in. The loader, which has the port for a computer's
 * commands, lets go of it (loader_usb_borrow()); the device is given its 5 V, the controller is turned round (dwc3.c) and
 * driven as a host (xhci.c), and what the device says of itself is read (usb_audio.c). When it is pulled out all of that is
 * undone, and a computer finds the loader again.
 *
 * One thread does it all and polls: every half second for something in the port, every few milliseconds while it plays.
 * Packets go out without a break from then on, silence in them when Darwin plays nothing: a device that stops getting them
 * clicks. Its clock and the one Darwin writes by are both made from the phone's crystal, or the device says how fast it
 * plays; what is left of a difference is made up a frame at a time.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/audio.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "cache.h"
#include "dwc3.h"
#include "kernel.h"
#include "log.h"
#include "usb_audio.h"
#include "usb_port.h"
#include "xhci.h"

extern bool loader_usb_borrow(bool want);

#define LOOK_MS                 500
#define ROUND_MS                4
#define AHEAD_EIGHTHS           192u            /* of a millisecond: how much is given ahead of what is played */
#define RING_FRAMES             8192u           /* of Darwin's, on their way: a power of two */
#define KEEP_FRAMES             1200u           /* held before it flows: Darwin writes in pieces of up to 1024 */
#define SPARE_FRAMES            1200u           /* more than that never touched in a second: the device is the slower one */
#define SECOND_FRAMES           USB_AUDIO_RATE
#define EVEN_OUT_EVERY          240u            /* frames between two that are left out, or played twice */
#define TRIES                   3
#define DESCRIPTORS_MOST        4096u

/* requests: to and from the device, an interface, an endpoint; the standard ones, and the audio class' */
#define FROM_DEVICE             0x80
#define TO_DEVICE               0x00
#define TO_INTERFACE            0x01
#define CLASS_TO_INTERFACE      0x21
#define CLASS_FROM_INTERFACE    0xa1
#define CLASS_TO_ENDPOINT       0x22
#define GET_DESCRIPTOR          6
#define SET_CONFIGURATION       9
#define SET_INTERFACE           11
#define SET_CUR                 0x01            /* 2.0: CUR, both ways */
#define GET_CUR_2               0x01
#define GET_MAX                 0x83
#define GET_RANGE_2             0x02
#define GET_CLUSTER_3           0x06
#define CONTROL_POWER           0x0200
#define CONTROL_RATE            0x0100
#define CONTROL_MUTE            0x0100
#define CONTROL_VOLUME          0x0200

static uint32_t most_below = 48;
static volatile uint8_t *shared;
static uint64_t shared_physical;
static uint8_t described[DESCRIPTORS_MOST];

static struct usb_audio phones;
static bool high_speed;

static int16_t ring[2 * RING_FRAMES];
static uint32_t ring_in, ring_out;
static bool flowing;
static uint32_t waited, lowest, counted, to_even_out;   /* frames of silence since there is something to play; ... */
static int uneven;                                      /* 1: one is left out now and then; -1: played twice; 0: neither */
static uint32_t gain, ran_dry;

static bool leaving, at_it;

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* ---- Darwin's samples ---- */

/* From the writer's thread, board/audio.c's lock held: it never waits. */
static uint32_t
take(const int16_t *frames, uint32_t count)
{
	const uint32_t in = ring_in, room = RING_FRAMES - (in - __atomic_load_n(&ring_out, __ATOMIC_ACQUIRE)), taken = MIN(count, room);

	for (uint32_t i = 0; i < taken; i++) {
		ring[2 * ((in + i) % RING_FRAMES)] = frames[2 * i];
		ring[2 * ((in + i) % RING_FRAMES) + 1] = frames[2 * i + 1];
	}
	__atomic_store_n(&ring_in, in + taken, __ATOMIC_RELEASE);
	return taken;
}

/* The next COUNT frames to play, silence where there are none. */
static void
next(int16_t *to, uint32_t count)
{
	uint32_t there = __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE) - ring_out, out = ring_out;

	if (!flowing) {
		/* (held until there is some in hand; a sound shorter than that is let go after as long) */
		waited = there == 0 ? 0 : waited + count;
		flowing = there >= KEEP_FRAMES || waited >= KEEP_FRAMES;
		lowest = RING_FRAMES;
		counted = to_even_out = 0;
		uneven = 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (!flowing || there == 0) {
			ran_dry += flowing;
			flowing = false;
			waited = 0;
			to[2 * i] = to[2 * i + 1] = 0;
			continue;
		}
		to[2 * i] = ring[2 * (out % RING_FRAMES)];
		to[2 * i + 1] = ring[2 * (out % RING_FRAMES) + 1];
		if (uneven != 0 && ++to_even_out >= EVEN_OUT_EVERY && (uneven < 0 || there > 1)) {
			to_even_out = 0;
			out += uneven > 0 ? 2 : 0;
			there -= uneven > 0 ? 2 : 0;
		} else {
			out++;
			there--;
		}
	}
	__atomic_store_n(&ring_out, out, __ATOMIC_RELEASE);
	lowest = MIN(lowest, there);
	counted += count;
	if (counted >= SECOND_FRAMES) {
		uneven = !flowing ? 0 : lowest > KEEP_FRAMES + SPARE_FRAMES ? 1 : lowest < 64 ? -1 : 0;
		lowest = RING_FRAMES;
		counted = 0;
	}
}

/* As loud as Darwin says, a step at a time. */
static void
follow_volume(void)
{
	uint32_t below = 0, generation, wanted;
	bool muted = false;

	(void)hakios_audio_volume(&below, &muted, &generation);
	wanted = muted ? 0 : usb_audio_gain(most_below + below);
	gain = wanted > gain ? gain + (wanted - gain + 7) / 8 : gain - (gain - wanted + 7) / 8;
}

/* ---- the device ---- */

static int
get_descriptor(uint8_t kind, uint8_t index, void *to, uint16_t length)
{
	return xhci_request(FROM_DEVICE, GET_DESCRIPTOR, (uint16_t)(kind << 8 | index), 0, to, length);
}

/* What the device is: PHONES is filled if there is a way to play through it. */
static bool
look_at_device(void)
{
	uint8_t device[18] = { 0 };
	uint32_t last = 0;
	bool found = false;

	if (get_descriptor(1, 0, device, sizeof(device)) != sizeof(device)) {
		hakios_say("headphones: the device does not say what it is\n");
		return false;
	}
	for (uint8_t i = 0; i < MIN(device[17], 4) && !found; i++) {
		uint32_t length;
		int got = get_descriptor(2, i, described, 9);

		length = got == 9 ? (uint32_t)described[2] | (uint32_t)described[3] << 8 : 0;
		if (length < 9 || length > sizeof(described)) {
			continue;
		}
		got = get_descriptor(2, i, described, (uint16_t)length);
		last = got > 0 ? (uint32_t)got : 0;
		found = got > 0 && usb_audio_find(described, (uint32_t)got, high_speed, &phones);
	}
	hakios_say("headphones: device %02x%02x:%02x%02x at %s speed, %u configurations: %s\n", device[9], device[8], device[11], device[10],
	    high_speed ? "high" : "full", device[17], found ? "it takes our sound" : "NOTHING IN IT TAKES 48000 FRAMES A SECOND");
	for (uint32_t at = 0; !found && at < MIN(last, 512); at += 32) {
		char line[3 * 32 + 1];          /* (what it is, then: for the next version of usb_audio.c) */

		for (uint32_t i = 0; i < 32; i++) {
			snprintf(line + 3 * i, 4, " %02x", described[at + i]);
		}
		hakios_say("headphones: %3u:%s\n", at, line);
	}
	if (found) {
		hakios_say("headphones: audio %u.0, interface %u.%u, endpoint %02x of %u bytes every %u, %u channels of %u bits in %u bytes, "
		    "clock %u, feedback %02x, volume unit %u (%x, %x)\n", phones.version, phones.interface, phones.alternate, phones.endpoint,
		    phones.packet, phones.interval, phones.channels, phones.bits, phones.bytes, phones.clock, phones.feedback, phones.unit,
		    phones.mutes, phones.volumes);
	}
	return found;
}

static uint16_t
unit_index(uint8_t unit)
{
	return (uint16_t)(unit << 8 | phones.control);
}

/* Its own volume to its most, or to 0 dB where it could go past that: how loud it plays is said in the samples. */
static void
open_volume(void)
{
	for (uint8_t c = 0; c < 3; c++) {
		uint8_t v[8] = { 0 };
		int got;
		int16_t most;

		if (phones.mutes >> c & 1) {
			(void)xhci_request(CLASS_TO_INTERFACE, SET_CUR, CONTROL_MUTE | c, unit_index(phones.unit), v, 1);
		}
		if (!(phones.volumes >> c & 1)) {
			continue;
		}
		if (phones.version >= 2) {
			/* how many ranges, then the first one's least, most and step */
			got = xhci_request(CLASS_FROM_INTERFACE, GET_RANGE_2, CONTROL_VOLUME | c, unit_index(phones.unit), v, 8);
			most = (int16_t)(v[4] | v[5] << 8);
			got = got >= 6 ? 2 : 0;
		} else {
			got = xhci_request(CLASS_FROM_INTERFACE, GET_MAX, CONTROL_VOLUME | c, unit_index(phones.unit), v, 2);
			most = (int16_t)(v[0] | v[1] << 8);
		}
		if (got != 2) {
			continue;               /* (left as it comes) */
		}
		most = MIN(most, 0);
		v[0] = (uint8_t)most;
		v[1] = (uint8_t)((uint16_t)most >> 8);
		got = xhci_request(CLASS_TO_INTERFACE, SET_CUR, CONTROL_VOLUME | c, unit_index(phones.unit), v, 2);
		hakios_say("headphones: channel %u at its most: %d/256 dB%s\n", c, most, got == 2 ? "" : ": REFUSED");
	}
}

/* 3.0: the part that plays is woken, and asked how many channels it takes. */
static bool
wake_and_count(void)
{
	uint8_t state = 0, cluster[7] = { 0 };          /* D0: awake; length, kind, subtype, its number, channels */
	int woken = 0, got;

	if (phones.power != 0) {
		woken = xhci_request(CLASS_TO_INTERFACE, SET_CUR, CONTROL_POWER, unit_index(phones.power), &state, 1);
	}
	got = xhci_request(CLASS_FROM_INTERFACE, GET_CLUSTER_3, phones.cluster, phones.control, cluster, sizeof(cluster));
	hakios_say("headphones: part %u woken (%d), cluster %x (%d) of %u channels, taken for %u\n", phones.power, woken, phones.cluster, got,
	    cluster[6], phones.channels);
	if (got != sizeof(cluster) || cluster[6] == phones.channels) {
		return true;                    /* (it does not say: what its packets have room for) */
	}
	phones.channels = cluster[6];
	return phones.channels == 1;            /* (a packet with room for two has it for one) */
}

static bool
set_up(void)
{
	uint8_t rate[4] = { USB_AUDIO_RATE & 0xff, USB_AUDIO_RATE >> 8 & 0xff, USB_AUDIO_RATE >> 16, 0 }, is[4] = { 0 };
	int error;

	error = xhci_request(TO_DEVICE, SET_CONFIGURATION, phones.configuration, 0, NULL, 0);
	if (error < 0) {
		hakios_say("headphones: the configuration is refused (%d)\n", error);
		return false;
	}
	if (phones.version == 3 && !wake_and_count()) {
		return false;
	}
	if (phones.version >= 2 && phones.clock != 0) {
		/* (a clock of one rate may refuse to be told: what it says then counts) */
		error = xhci_request(CLASS_TO_INTERFACE, SET_CUR, CONTROL_RATE, unit_index(phones.clock), rate, 4);
		if (xhci_request(CLASS_FROM_INTERFACE, GET_CUR_2, CONTROL_RATE, unit_index(phones.clock), is, 4) == 4 &&
		    memcmp(is, rate, 4) != 0) {
			hakios_say("headphones: their clock stays at %u (%d)\n", (uint32_t)is[0] | (uint32_t)is[1] << 8 | (uint32_t)is[2] << 16, error);
			return false;
		}
	}
	if (xhci_open(phones.endpoint, phones.interval, phones.packet, phones.feedback, phones.feedback_interval, phones.feedback_packet) != 0) {
		return false;
	}
	error = xhci_request(TO_INTERFACE, SET_INTERFACE, phones.alternate, phones.interface, NULL, 0);
	if (error < 0) {
		hakios_say("headphones: the interface's setting is refused (%d)\n", error);
		return false;
	}
	if (phones.version == 1 && phones.asks_rate) {
		error = xhci_request(CLASS_TO_ENDPOINT, SET_CUR, CONTROL_RATE, phones.endpoint, rate, 3);
		if (error < 0) {
			hakios_say("headphones: the rate is refused (%d): as it comes\n", error);
		}
	}
	if (phones.unit != 0) {
		open_volume();
	}
	return true;
}

static void
give(uint32_t count)
{
	static int16_t frames[2 * (USB_AUDIO_PACKET_MOST / 2)];
	static _Alignas(4) uint8_t packed[USB_AUDIO_PACKET_MOST];
	volatile uint8_t *to = xhci_sound_next();
	uint32_t length;

	count = MIN(count, MIN(phones.packet, USB_AUDIO_PACKET_MOST) / ((uint32_t)phones.channels * phones.bytes));
	next(frames, count);
	length = usb_audio_pack(&phones, packed, frames, count, gain);
	for (uint32_t i = 0; i < length; i += 4) {
		*(volatile uint32_t *)(volatile void *)(to + i) = *(const uint32_t *)(const void *)(packed + i);
	}
	xhci_sound_give(length);
}

/* Until they are pulled out, or do not take it any more. */
static void
play(void)
{
	const uint32_t eighths = usb_audio_eighths(&phones, phones.interval, high_speed);
	const uint32_t ahead = MAX(MIN(AHEAD_EIGHTHS / eighths, XHCI_PACKETS_MOST), 10);
	const uint64_t began = now_ms();
	uint64_t looked = began, said = began;
	uint32_t rate = (USB_AUDIO_RATE / 1000) << 16, part = 0;
	const char *why = "the run ends";

	__atomic_store_n(&ring_out, __atomic_load_n(&ring_in, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
	flowing = false;
	waited = gain = ran_dry = 0;
	hakios_audio_set_headphones(take);
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		const uint64_t now = now_ms();
		uint8_t back[4];
		uint32_t length, given = 0;

		xhci_poll();
		if (!xhci_connected()) {
			why = "gone from the bus";
			break;
		}
		if (now - looked >= LOOK_MS) {
			const int port = hakios_max77705_port();

			looked = now;
			if (port >= 0 && port != HAKIOS_PORT_DEVICE && port != HAKIOS_PORT_PERHAPS) {
				why = "pulled out";
				break;
			}
		}
		length = xhci_back(back);
		if (length != 0) {
			const uint32_t fast = usb_audio_feedback(back, length, high_speed);

			rate = fast != 0 ? fast : rate;
		}
		follow_volume();
		while (xhci_sound_ahead() < ahead && given < ahead) {
			part += (uint32_t)((uint64_t)rate * eighths / 8);
			give(part >> 16);
			part &= 0xffff;
			given++;
		}
		if (given != 0) {
			xhci_sound_go();
		}
		if (now - said >= 10000) {
			const struct xhci_troubles t = xhci_troubles();

			said = now;
			hakios_say("headphones: %llu s: %u frames in hand, %u.%03u a ms; packets late %u, failed %u, none %u times; silence put in %u times\n",
			    (now - began) / 1000, ring_in - ring_out, rate >> 16, (rate & 0xffff) * 1000 >> 16, t.missed, t.failed, t.dry, ran_dry);
		}
		delay_for_interval(ROUND_MS, NSEC_PER_MSEC);
	}
	hakios_audio_set_headphones(NULL);
	hakios_say("headphones: played for %llu s; %s\n", (now_ms() - began) / 1000, why);
}

/* ---- the port ---- */

/* From something in the port to nothing in it. True: it played, or there is nothing here that could. */
static bool
session(void)
{
	bool done = false;
	vm_offset_t registers;

	if (!loader_usb_borrow(true)) {
		hakios_say("headphones: the loader keeps the USB port (an older one?)\n");
		return true;
	}
	__atomic_store_n(&at_it, true, __ATOMIC_SEQ_CST);
	if (!hakios_max77705_lines()) {
		hakios_say("headphones: the port's chip does not say that the data lines are ours: going on\n");
	}
	registers = hakios_dwc3_host();
	if (registers != 0 && xhci_start(registers, shared, shared_physical) == 0) {
		uint64_t since;

		if (!hakios_max77705_power(true)) {
			hakios_say("headphones: NO 5 V FOR THEM\n");
		}
		for (since = now_ms(); !xhci_connected() && now_ms() - since < 3000 && !leaving;) {
			delay_for_interval(20, NSEC_PER_MSEC);
		}
		if (xhci_connected()) {
			enum xhci_speed speed;

			delay_for_interval(200, NSEC_PER_MSEC); /* (its plug all the way in, and its own start) */
			speed = xhci_attach();
			high_speed = speed == XHCI_HIGH;
			if (speed == XHCI_FULL || speed == XHCI_HIGH) {
				done = !look_at_device();
				if (!done && set_up()) {
					play();
					done = true;
				}
			}
		} else {
			hakios_say("headphones: something is in the port, but nothing on the bus\n");
		}
	}
	(void)hakios_max77705_power(false);     /* (first: a computer may be plugged in next, and brings its own) */
	xhci_stop();
	hakios_dwc3_host_end();
	__atomic_store_n(&at_it, false, __ATOMIC_SEQ_CST);
	(void)loader_usb_borrow(false);
	return done;
}

static void
headphones_thread(__unused void *argument, __unused wait_result_t result)
{
	unsigned seen = 0, failed = 0, said = 0;
	int was = -2;

	delay_for_interval(5, NSEC_PER_SEC);    /* (nothing is plugged in as it starts; the start's own work first) */
	(void)hakios_max77705_look();
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		const int port = hakios_max77705_port();

		if (port != was) {
			static const char *const names[] = { "nothing", "a computer or a charger", "a device", "an adapter this phone cannot use",
			    "somebody, the chip does not say who" };

			hakios_say("headphones: in the USB port: %s (%d)\n", port >= 0 && port < 5 ? names[port] : "?", port);
			if (port == HAKIOS_PORT_EMPTY) {
				hakios_max77705_left();
			}
			was = port;
			said = 0;
		}
		if (said++ < 120) {
			hakios_max77705_say();          /* (a minute after a change) */
		}
		if (port != HAKIOS_PORT_DEVICE && port != HAKIOS_PORT_PERHAPS) {
			seen = failed = 0;
		} else if (++seen >= 2 && failed < TRIES) {
			failed = session() ? TRIES : failed + 1;        /* (once more only when it has been out) */
			seen = 1;
			was = -2;
		}
		delay_for_interval(LOOK_MS, NSEC_PER_MSEC);
	}
}

void
hakios_headphones_init(void)
{
	const struct hakios_board *board = hakios_board();
	vm_offset_t memory = 0;
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("headphones", &on, sizeof(on)) || on == 0 || board == NULL || strcmp(board->soc, "exynos990") != 0) {
		return;
	}
	(void)PE_parse_boot_argn("headphones_below", &most_below, sizeof(most_below));
	most_below = MIN(most_below, HAKIOS_AUDIO_BELOW_MOST);
	if (kmem_alloc_contig(kernel_map, &memory, XHCI_MEMORY, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		hakios_say("headphones: no memory for the USB controller\n");
		return;
	}
	FlushPoC_DcacheRegion(memory, XHCI_MEMORY);
	shared_physical = kvtophys(memory);
	shared = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)shared_physical, XHCI_MEMORY, VM_WIMG_WCOMB);
	if (kernel_thread_start_priority((thread_continue_t)headphones_thread, NULL, 90, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios headphones");
		thread_deallocate(thread);
	}
}

/* The run's end (loader_return.c), nobody else running: the controller off the memory, no 5 V, the port the loader's. */
void
hakios_headphones_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&at_it, __ATOMIC_SEQ_CST)) {
		return;
	}
	xhci_stop();
	(void)hakios_max77705_power(false);
	hakios_dwc3_host_end();
	(void)loader_usb_borrow(false);
}
