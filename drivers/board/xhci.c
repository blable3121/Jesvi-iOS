/*
 * A USB host controller of the xHCI kind, driven as far as headphones need it: one device straight on a port (no hub), its
 * endpoint 0, one endpoint that takes sound and one that says how fast it is played. From the xHCI specification, 1.1.
 *
 * All it shares with the controller is one piece of memory, mapped without caching:
 *
 *   0x00000  the table of devices, the event ring's table, the list of the controller's own pages
 *   0x01000  the device as the controller sees it; 0x07000 as it is told to see it
 *   0x02400  commands; 0x02800 endpoint 0; 0x02c00 the endpoint that says how fast: rings of 64
 *   0x03000  events: a ring of 256
 *   0x04000  packets of sound: a ring of 256
 *   0x05000  what a request brings or takes; 0x06000 what the other endpoint said
 *   0x08000  the packets' bytes, 512 each; 0x28000 the controller's own pages, 32 at the most
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>

#include "cache.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "xhci.h"

/* the registers: the controller's own, then the ones it runs by (OP), the event ring's (RT) and the doorbells (DB) */
#define HCSPARAMS1              0x04u
#define HCSPARAMS2              0x08u
#define HCCPARAMS1              0x10u
#define  HCC_BIG_CONTEXTS       (1u << 2)
#define DBOFF                   0x14u
#define RTSOFF                  0x18u
#define USBCMD                  0x00u
#define  CMD_RUN                (1u << 0)
#define  CMD_RESET              (1u << 1)
#define USBSTS                  0x04u
#define  STS_HALTED             (1u << 0)
#define  STS_FATAL              (1u << 2)
#define  STS_NOT_READY          (1u << 11)
#define PAGESIZE                0x08u
#define CRCR                    0x18u
#define DCBAAP                  0x30u
#define CONFIG                  0x38u
#define PORTSC(port)            (0x400u + 0x10u * ((port) - 1u))
#define  PORT_CONNECTED         (1u << 0)
#define  PORT_ENABLED           (1u << 1)
#define  PORT_RESET             (1u << 4)
#define  PORT_POWER             (1u << 9)
#define  PORT_SPEED(v)          ((v) >> 10 & 0xfu)
#define  PORT_CHANGES           (0x7fu << 17)                   /* written 1, each is 0 again */
#define  PORT_RESET_DONE        (1u << 21)
#define  PORT_KEEP              (PORT_POWER | 3u << 14 | 7u << 25)      /* what a write must give back as it was read */
#define IMAN                    0x20u
#define IMOD                    0x24u
#define ERSTSZ                  0x28u
#define ERSTBA                  0x30u
#define ERDP                    0x38u
#define  ERDP_BUSY              (1u << 3)

/* a TRB's last word: what it is, and whose */
#define TRB_CYCLE               (1u << 0)
#define TRB_TOGGLE              (1u << 1)                       /* a link's: the ring's other half of the coin from here */
#define TRB_SHORT               (1u << 2)                       /* an event for a short packet too */
#define TRB_EVENT               (1u << 5)
#define TRB_INLINE              (1u << 6)                       /* a request's eight bytes are in the TRB */
#define TRB_IN                  (1u << 16)
#define TRB_SOON                (1u << 31)                      /* a packet of sound: at the next turn */
#define TRB(kind)               ((uint32_t)(kind) << 10)
#define TRB_KIND(v)             ((v) >> 10 & 0x3fu)
enum { NORMAL = 1, SETUP, DATA, STATUS, ISOCH, LINK, ENABLE_SLOT = 9, ADDRESS_DEVICE = 11, CONFIGURE, EVALUATE, RESET_ENDPOINT,
       SET_DEQUEUE = 16, TRANSFER_EVENT = 32, COMMAND_EVENT, PORT_EVENT, CONTROLLER_EVENT = 37 };
#define CODE(v)                 ((v) >> 24)
enum { SUCCESS = 1, STALLED = 6, SHORT_PACKET = 13, RING_UNDERRUN, RING_OVERRUN, MISSED_SERVICE = 23 };

enum { M_TABLE = 0x0000, M_EVENT_TABLE = 0x0800, M_PAGE_LIST = 0x0900, M_DEVICE = 0x1000, M_COMMANDS = 0x2400,
       M_CONTROL = 0x2800, M_BACK = 0x2c00, M_EVENTS = 0x3000, M_SOUND = 0x4000, M_DATA = 0x5000, M_SAID = 0x6000, M_INPUT = 0x7000,
       M_PACKETS = 0x8000, M_PAGES = 0x28000 };
#define DATA_MOST               0x1000u
#define PAGES_MOST              32u
#define EVENTS                  256u
#define SMALL_RING              64u
#define SOUND_RING              256u
#define SAID_EACH               16u

struct ring { uint32_t at, size, put, cycle; };         /* size: the link at its end counted */

static vm_offset_t caps, op, run, bells;
static volatile uint8_t *memory;
static uint64_t physical;
static unsigned ports, port, slot, context_bytes;
static struct ring commands, control, back, sound;
static uint32_t event_at, event_cycle;
static unsigned out_dci, back_dci;
static bool started, open;
static uint32_t sound_done;                             /* the place in the ring after the last packet that has gone */
static uint32_t sound_ahead, back_each, back_length;
static uint8_t back_said[4];
static struct xhci_troubles troubles;

static struct { bool there; uint32_t code, slot; } command_answer;
static struct { bool data, done; uint32_t code, left; } control_answer;

static volatile uint32_t *
word(uint32_t at)
{
	return (volatile uint32_t *)(volatile void *)(memory + at);
}

static void
clear(uint32_t at, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes; i += 4) {
		*word(at + i) = 0;
	}
}

static void
put_address(uint32_t at, uint64_t address)
{
	word(at)[0] = (uint32_t)address;
	word(at)[1] = (uint32_t)(address >> 32);
}

static void
write_address(vm_offset_t reg, uint64_t address)
{
	wr(reg, (uint32_t)address);
	wr(reg + 4, (uint32_t)(address >> 32));
}

/* REG & MASK is WANTED within MS. */
static bool
becomes(vm_offset_t reg, uint32_t mask, uint32_t wanted, unsigned ms)
{
	for (unsigned us = 0; us < ms * 1000; us += 50) {
		if ((rd(reg) & mask) == wanted) {
			return true;
		}
		delay(50);
	}
	return (rd(reg) & mask) == wanted;
}

/* ---- rings ---- */

static void
ring_new(struct ring *r, uint32_t at, uint32_t size)
{
	clear(at, size * 16);
	*r = (struct ring){ .at = at, .size = size, .put = 0, .cycle = TRB_CYCLE };
}

static uint32_t
ring_put(struct ring *r, uint64_t what, uint32_t status, uint32_t kind)
{
	const uint32_t place = r->put;
	volatile uint32_t *t = word(r->at + 16 * place);

	t[0] = (uint32_t)what;
	t[1] = (uint32_t)(what >> 32);
	t[2] = status;
	hakios_barrier();               /* (its last word makes it the controller's) */
	t[3] = kind | r->cycle;
	if (++r->put == r->size - 1) {
		t = word(r->at + 16 * r->put);
		put_address(r->at + 16 * r->put, physical + r->at);
		t[2] = 0;
		hakios_barrier();
		t[3] = TRB(LINK) | TRB_TOGGLE | r->cycle;
		r->cycle ^= TRB_CYCLE;
		r->put = 0;
	}
	return place;
}

static void
ring_bell(unsigned which, unsigned target)
{
	hakios_barrier();
	wr(bells + 4 * which, target);
}

/* ---- events ---- */

/* The place of a TRB in a ring by its physical address; the ring's size if it is not in it. */
static uint32_t
place_of(const struct ring *r, uint64_t trb)
{
	const uint64_t from = physical + r->at;

	return trb >= from && trb < from + 16 * (r->size - 1) ? (uint32_t)((trb - from) / 16) : r->size;
}

static uint32_t
between(uint32_t from, uint32_t to)
{
	return (to + SOUND_RING - 1 - from) % (SOUND_RING - 1);
}

static void
back_listen(uint32_t place)
{
	(void)ring_put(&back, physical + M_SAID + SAID_EACH * place, back_each, TRB(ISOCH) | TRB_SOON | TRB_EVENT | TRB_SHORT);
}

static void
transfer_event(const uint32_t e[4])
{
	const uint64_t trb = (uint64_t)e[1] << 32 | e[0];
	const unsigned dci = e[3] >> 16 & 0x1f;
	const uint32_t code = CODE(e[2]), left = e[2] & 0xffffff;

	if (dci == 1) {
		const uint32_t place = place_of(&control, trb);
		const bool is_data = place < control.size && TRB_KIND(word(control.at + 16 * place)[3]) == DATA;

		if (is_data) {
			control_answer.data = true;
			control_answer.left = left;
		}
		if (!is_data || (code != SUCCESS && code != SHORT_PACKET)) {
			control_answer.code = code;
			control_answer.done = true;
		}
	} else if (open && dci == out_dci) {
		const uint32_t place = place_of(&sound, trb);

		if (code == RING_UNDERRUN) {
			/* (what has gone is counted by the next packet that says so; the next ones given ring the bell) */
			troubles.dry++;
			return;
		}
		troubles.missed += code == MISSED_SERVICE;
		troubles.failed += code != SUCCESS && code != SHORT_PACKET && code != MISSED_SERVICE;
		if (place < SOUND_RING) {
			const uint32_t after = (place + 1) % (SOUND_RING - 1), gone = between(sound_done, after);

			if (gone <= sound_ahead) {
				sound_ahead -= gone;
				sound_done = after;
			}
		}
	} else if (open && back_dci != 0 && dci == back_dci) {
		const uint32_t place = place_of(&back, trb);

		if (place >= SMALL_RING) {
			return;                 /* (it ran dry: the ones given below ring the bell) */
		}
		if ((code == SUCCESS || code == SHORT_PACKET) && left < back_each) {
			back_length = back_each - left;
			for (uint32_t i = 0; i < back_length; i++) {
				back_said[i] = memory[M_SAID + SAID_EACH * place + i];
			}
		}
		back_listen(back.put);
		ring_bell(slot, back_dci);
	}
}

void
xhci_poll(void)
{
	uint32_t taken = 0;

	if (!started) {
		return;
	}
	while (taken < 4 * EVENTS) {
		volatile uint32_t *t = word(M_EVENTS + 16 * event_at);
		uint32_t e[4];

		e[3] = t[3];
		if ((e[3] & TRB_CYCLE) != event_cycle) {
			break;
		}
		hakios_barrier();
		e[0] = t[0];
		e[1] = t[1];
		e[2] = t[2];
		taken++;
		if (++event_at == EVENTS) {
			event_at = 0;
			event_cycle ^= TRB_CYCLE;
		}
		switch (TRB_KIND(e[3])) {
		case TRANSFER_EVENT:
			transfer_event(e);
			break;
		case COMMAND_EVENT:
			command_answer.code = CODE(e[2]);
			command_answer.slot = e[3] >> 24;
			command_answer.there = true;
			break;
		case CONTROLLER_EVENT:
			hakios_say("usb host: the controller says %u\n", CODE(e[2]));
			break;
		default:
			break;                  /* (a port's: its register is looked at) */
		}
	}
	if (taken != 0) {
		write_address(run + ERDP, (physical + M_EVENTS + 16 * event_at) | ERDP_BUSY);
	}
}

/* ---- commands ---- */

/* The code the controller answers with; 0: it does not. */
static uint32_t
command(uint64_t what, uint32_t kind)
{
	command_answer.there = false;
	(void)ring_put(&commands, what, 0, kind);
	ring_bell(0, 0);
	for (unsigned us = 0; us < 500000; us += 50) {
		xhci_poll();
		if (command_answer.there) {
			return command_answer.code;
		}
		delay(50);
	}
	return 0;
}

/* The contexts: 32 or 64 bytes each. In the input the first says which of the others count. */
static uint32_t
input(unsigned dci)
{
	return M_INPUT + context_bytes * (dci + 1);
}

static void
endpoint_context(unsigned dci, unsigned type, unsigned interval, uint32_t packet, unsigned errors, uint64_t ring, uint32_t average, uint32_t each)
{
	volatile uint32_t *c = word(input(dci));

	clear(input(dci), context_bytes);
	c[0] = interval << 16;
	c[1] = errors << 1 | type << 3 | packet << 16;
	c[2] = (uint32_t)ring | TRB_CYCLE;
	c[3] = (uint32_t)(ring >> 32);
	c[4] = average | each << 16;
}

/* ---- the controller ---- */

int
xhci_start(vm_offset_t regs, volatile uint8_t *shared, uint64_t shared_physical)
{
	uint32_t params2, pages;

	started = open = false;
	memory = shared;
	physical = shared_physical;
	caps = regs;
	op = caps + (rd(caps) & 0xff);
	run = caps + (rd(caps + RTSOFF) & ~0x1fu);
	bells = caps + (rd(caps + DBOFF) & ~3u);
	ports = rd(caps + HCSPARAMS1) >> 24;
	context_bytes = rd(caps + HCCPARAMS1) & HCC_BIG_CONTEXTS ? 64 : 32;
	params2 = rd(caps + HCSPARAMS2);
	pages = params2 >> 27 | (params2 >> 21 & 0x1f) << 5;
	if (op == caps || ports == 0 || ports > 15) {
		hakios_say("usb host: no xHCI there (%08x, %u ports)\n", rd(caps), ports);
		return ENODEV;
	}
	if (pages > PAGES_MOST || !(rd(op + PAGESIZE) & 1)) {
		hakios_say("usb host: it wants %u pages for itself (sizes %#x)\n", pages, rd(op + PAGESIZE));
		return ENOMEM;
	}
	wr(op + USBCMD, rd(op + USBCMD) & ~CMD_RUN);
	if (!becomes(op + USBSTS, STS_HALTED, STS_HALTED, 100)) {
		hakios_say("usb host: it does not halt (%08x)\n", rd(op + USBSTS));
		return ETIMEDOUT;
	}
	wr(op + USBCMD, CMD_RESET);
	if (!becomes(op + USBCMD, CMD_RESET, 0, 1000) || !becomes(op + USBSTS, STS_NOT_READY, 0, 1000)) {
		hakios_say("usb host: its reset does not end (%08x, %08x)\n", rd(op + USBCMD), rd(op + USBSTS));
		return ETIMEDOUT;
	}

	clear(0, M_PACKETS);
	for (uint32_t i = 0; i < pages; i++) {
		clear(M_PAGES + 0x1000 * i, 0x1000);
		put_address(M_PAGE_LIST + 8 * i, physical + M_PAGES + 0x1000 * i);
	}
	if (pages != 0) {
		put_address(M_TABLE, physical + M_PAGE_LIST);
	}
	ring_new(&commands, M_COMMANDS, SMALL_RING);
	event_at = 0;
	event_cycle = TRB_CYCLE;
	put_address(M_EVENT_TABLE, physical + M_EVENTS);
	*word(M_EVENT_TABLE + 8) = EVENTS;
	port = slot = out_dci = back_dci = 0;
	sound_ahead = sound_done = back_length = 0;
	troubles = (struct xhci_troubles){ 0 };
	hakios_barrier();

	wr(op + CONFIG, 1);             /* one device */
	write_address(op + DCBAAP, physical + M_TABLE);
	write_address(op + CRCR, (physical + M_COMMANDS) | TRB_CYCLE);
	wr(run + IMOD, 0);
	wr(run + IMAN, 1);              /* (pending: off; and no interrupt) */
	wr(run + ERSTSZ, 1);
	write_address(run + ERDP, physical + M_EVENTS);
	/* (Synopsys' controller reads the table as soon as the lower half is written) */
	wr(run + ERSTBA + 4, (uint32_t)((physical + M_EVENT_TABLE) >> 32));
	wr(run + ERSTBA, (uint32_t)(physical + M_EVENT_TABLE));
	wr(op + USBCMD, CMD_RUN);
	if (!becomes(op + USBSTS, STS_HALTED, 0, 100)) {
		hakios_say("usb host: it does not run (%08x)\n", rd(op + USBSTS));
		return ETIMEDOUT;
	}
	started = true;
	for (unsigned p = 1; p <= ports; p++) {
		wr(op + PORTSC(p), (rd(op + PORTSC(p)) & PORT_KEEP) | PORT_POWER);
	}
	hakios_say("usb host: running: %u ports, %u pages of its own, contexts of %u bytes\n", ports, pages, context_bytes);
	return 0;
}

void
xhci_stop(void)
{
	if (!started) {
		return;
	}
	started = open = false;
	wr(op + USBCMD, 0);
	(void)becomes(op + USBSTS, STS_HALTED, STS_HALTED, 100);
	wr(op + USBCMD, CMD_RESET);     /* (nothing of it goes on, whatever state it was in) */
	(void)becomes(op + USBCMD, CMD_RESET, 0, 100);
}

bool
xhci_connected(void)
{
	if (!started) {
		return false;
	}
	if (rd(op + USBSTS) & STS_FATAL) {
		return false;
	}
	for (unsigned p = port != 0 ? port : 1; p <= (port != 0 ? port : ports); p++) {
		if (rd(op + PORTSC(p)) & PORT_CONNECTED) {
			return true;
		}
	}
	return false;
}

/* ---- the device ---- */

static bool
port_reset(unsigned p)
{
	wr(op + PORTSC(p), (rd(op + PORTSC(p)) & PORT_KEEP) | PORT_CHANGES);
	wr(op + PORTSC(p), (rd(op + PORTSC(p)) & PORT_KEEP) | PORT_RESET);
	if (!becomes(op + PORTSC(p), PORT_RESET_DONE, PORT_RESET_DONE, 500)) {
		return false;
	}
	wr(op + PORTSC(p), (rd(op + PORTSC(p)) & PORT_KEEP) | PORT_CHANGES);
	delay_for_interval(20, NSEC_PER_MSEC);          /* the device's time to come to itself: 10 ms and some */
	return (rd(op + PORTSC(p)) & (PORT_CONNECTED | PORT_ENABLED)) == (PORT_CONNECTED | PORT_ENABLED);
}

enum xhci_speed
xhci_attach(void)
{
	uint32_t speed, packet, code, status;
	uint8_t first[8];

	if (!started) {
		return XHCI_NOTHING;
	}
	for (port = 1; port <= ports && !(rd(op + PORTSC(port)) & PORT_CONNECTED); port++) {
	}
	if (port > ports) {
		port = 0;
		return XHCI_NOTHING;
	}
	if (!port_reset(port) && !port_reset(port)) {
		hakios_say("usb host: port %u does not come out of its reset (%08x)\n", port, rd(op + PORTSC(port)));
		return XHCI_NOTHING;
	}
	status = rd(op + PORTSC(port));
	speed = PORT_SPEED(status);
	if (speed != XHCI_FULL && speed != XHCI_LOW && speed != XHCI_HIGH) {
		hakios_say("usb host: a speed nobody here knows: %08x\n", status);
		return XHCI_NOTHING;
	}
	code = command(0, TRB(ENABLE_SLOT));
	slot = command_answer.slot;
	if (code != SUCCESS || slot == 0 || slot > 255) {
		hakios_say("usb host: no place for the device (%u)\n", code);
		return XHCI_NOTHING;
	}
	clear(M_DEVICE, 0x800);
	clear(M_INPUT, 33 * 64);
	put_address(M_TABLE + 8 * slot, physical + M_DEVICE);
	ring_new(&control, M_CONTROL, SMALL_RING);
	packet = speed == XHCI_LOW ? 8 : 64;            /* (at full speed a guess, until the device says) */
	word(M_INPUT)[1] = 3;                           /* the device and its endpoint 0 */
	word(input(0))[0] = speed << 20 | 1u << 27;
	word(input(0))[1] = port << 16;
	endpoint_context(1, 4, 0, packet, 3, physical + M_CONTROL, 8, 0);
	hakios_barrier();
	code = command(physical + M_INPUT, TRB(ADDRESS_DEVICE) | slot << 24);
	if (code != SUCCESS) {
		hakios_say("usb host: the device does not take its address (%u)\n", code);
		return XHCI_NOTHING;
	}
	delay_for_interval(10, NSEC_PER_MSEC);
	if (xhci_request(0x80, 6, 0x0100, 0, first, 8) != 8) {
		hakios_say("usb host: the device does not say what it is\n");
		return XHCI_NOTHING;
	}
	if (first[7] != packet && (first[7] == 8 || first[7] == 16 || first[7] == 32)) {
		clear(M_INPUT, 33 * 64);
		word(M_INPUT)[1] = 2;
		endpoint_context(1, 4, 0, first[7], 3, physical + M_CONTROL, 8, 0);
		hakios_barrier();
		code = command(physical + M_INPUT, TRB(EVALUATE) | slot << 24);
		if (code != SUCCESS) {
			hakios_say("usb host: endpoint 0 of %u bytes: refused (%u)\n", first[7], code);
			return XHCI_NOTHING;
		}
	}
	return (enum xhci_speed)speed;
}

/* Endpoint 0 after a refusal, or after no answer at all: its ring begins anew. */
static void
control_again(void)
{
	if (command(0, TRB(RESET_ENDPOINT) | 1u << 16 | slot << 24) == 0) {
		return;                 /* (the controller is gone) */
	}
	ring_new(&control, M_CONTROL, SMALL_RING);
	(void)command((physical + M_CONTROL) | TRB_CYCLE, TRB(SET_DEQUEUE) | 1u << 16 | slot << 24);
}

int
xhci_request(uint8_t type, uint8_t request, uint16_t value, uint16_t index, void *data, uint16_t length)
{
	const bool in = (type & 0x80) != 0;
	const uint64_t asked = (uint64_t)length << 48 | (uint64_t)index << 32 | (uint64_t)value << 16 | (uint64_t)request << 8 | type;
	uint32_t moved;

	if (!started || slot == 0) {
		return -ENODEV;
	}
	if (length > DATA_MOST) {
		return -EMSGSIZE;
	}
	for (uint32_t i = 0; !in && i < length; i++) {
		memory[M_DATA + i] = ((const uint8_t *)data)[i];
	}
	control_answer.data = control_answer.done = false;
	control_answer.code = control_answer.left = 0;
	(void)ring_put(&control, asked, 8, TRB(SETUP) | TRB_INLINE | (length == 0 ? 0 : in ? 3u : 2u) << 16);
	if (length != 0) {
		(void)ring_put(&control, physical + M_DATA, length, TRB(DATA) | (in ? TRB_IN : 0) | TRB_EVENT | TRB_SHORT);
	}
	(void)ring_put(&control, 0, 0, TRB(STATUS) | (in && length != 0 ? 0 : TRB_IN) | TRB_EVENT);
	ring_bell(slot, 1);
	for (unsigned us = 0; us < 1000000 && !control_answer.done; us += 100) {
		delay(100);
		xhci_poll();
	}
	if (!control_answer.done || control_answer.code != SUCCESS) {
		const int error = !control_answer.done ? -ETIMEDOUT : control_answer.code == STALLED ? -EPIPE : -EIO;

		control_again();
		return error;
	}
	moved = length - (control_answer.data && control_answer.left <= length ? control_answer.left : 0);
	for (uint32_t i = 0; in && i < moved; i++) {
		((uint8_t *)data)[i] = memory[M_DATA + i];
	}
	return (int)moved;
}

/* The controller's own way to say an interval: 2^n eighths of a millisecond. */
static unsigned
interval_of(uint8_t interval)
{
	const unsigned speed = PORT_SPEED(rd(op + PORTSC(port))), n = interval == 0 ? 0 : interval > 16 ? 15 : interval - 1u;

	return speed == XHCI_HIGH ? n : MIN(n + 3, 15);
}

int
xhci_open(uint8_t out, uint8_t out_interval, uint16_t out_packet, uint8_t from, uint8_t from_interval, uint16_t from_packet)
{
	const unsigned to_dci = 2u * (out & 0xf), from_dci = from != 0 ? 2u * (from & 0xf) + 1 : 0;
	uint32_t code;

	if (!started || slot == 0 || to_dci < 2 || from_dci == 1 || out_packet > 1024 || from_packet > 1024) {
		return EINVAL;
	}
	ring_new(&sound, M_SOUND, SOUND_RING);
	ring_new(&back, M_BACK, SMALL_RING);
	clear(M_INPUT, 33 * 64);
	word(M_INPUT)[1] = 1u | 1u << to_dci | (from_dci != 0 ? 1u << from_dci : 0);
	for (unsigned i = 0; i < 8; i++) {
		word(input(0))[i] = word(M_DEVICE)[i];
	}
	word(input(0))[0] = (word(input(0))[0] & ~(0x1fu << 27)) | MAX(to_dci, from_dci) << 27;
	endpoint_context(to_dci, 1, interval_of(out_interval), out_packet, 0, physical + M_SOUND, out_packet, out_packet);
	if (from_dci != 0) {
		endpoint_context(from_dci, 5, interval_of(from_interval), from_packet, 0, physical + M_BACK, from_packet, from_packet);
	}
	hakios_barrier();
	code = command(physical + M_INPUT, TRB(CONFIGURE) | slot << 24);
	if (code != SUCCESS) {
		hakios_say("usb host: the endpoints are refused (%u)\n", code);
		return EIO;
	}
	out_dci = to_dci;
	back_dci = from_dci;
	back_each = MIN(from_packet, 4);
	sound_ahead = sound_done = back_length = 0;
	open = true;
	if (back_dci != 0) {
		for (uint32_t i = 0; i < SMALL_RING / 2; i++) {
			back_listen(back.put);
		}
		ring_bell(slot, back_dci);
	}
	return 0;
}

/* ---- the sound ---- */

uint32_t
xhci_sound_ahead(void)
{
	return sound_ahead;
}

volatile uint8_t *
xhci_sound_next(void)
{
	return memory + M_PACKETS + XHCI_PACKET_MOST * sound.put;
}

void
xhci_sound_give(uint32_t length)
{
	const uint32_t place = sound.put;

	/* (an event for every eighth is enough to know how far it is, and for the ring's last) */
	(void)ring_put(&sound, physical + M_PACKETS + XHCI_PACKET_MOST * place, length,
	    TRB(ISOCH) | TRB_SOON | (place % 8 == 7 || place == SOUND_RING - 2 ? TRB_EVENT : 0));
	sound_ahead++;
}

void
xhci_sound_go(void)
{
	if (open) {
		ring_bell(slot, out_dci);
	}
}

uint32_t
xhci_back(uint8_t *said)
{
	const uint32_t length = back_length;

	for (uint32_t i = 0; i < length; i++) {
		said[i] = back_said[i];
	}
	back_length = 0;
	return length;
}

struct xhci_troubles
xhci_troubles(void)
{
	return troubles;
}
