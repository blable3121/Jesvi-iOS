/*
 * Broadcom's BCM4375 (B1), the Wi-Fi half of it, behind an Exynos 990's first PCI Express port (board/exynos_pcie.c).
 *
 * The chip has an ARM Cortex-R4 with some 1.3 MB of memory of its own, into which this puts the firmware the phone came
 * with and lets it run. From then on the two talk through rings in the phone's memory ("msgbuf"): requests, answers and
 * frames are items of a fixed size with the addresses of buffers in them; whoever has written an item moves an index in
 * the chip's memory and rings the other's bell. What the requests mean is board/bcm_sta.c's.
 *
 *   BAR 0    32 KB of registers: a window of 4 KB that is moved over the chip's own bus (configuration word 0x80), and at
 *            0x2000 the PCI Express core, where the bells are
 *   BAR 2    the chip's memory, by the address it has for the chip
 *
 * The way the chip is found, started and spoken to follows brcmfmac, Broadcom's own open driver in Linux (chip.c, pcie.c,
 * msgbuf.c), adapted under its licence:
 *
 *   Copyright (c) 2014 Broadcom Corporation
 *
 *   Permission to use, copy, modify, and/or distribute this software for any purpose with or without fee is hereby
 *   granted, provided that the above copyright notice and this permission notice appear in all copies.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL
 *   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 *   INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN
 *   AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 *   PERFORMANCE OF THIS SOFTWARE.
 *
 * What the newest chips want beside it (the bells' other place, what the host says it can do) is as Samsung's driver of
 * this phone has it. There is no IOMMU between the chip and memory, but the hypervisor lets it at the pieces it is given
 * here and no others. Nothing keeps the caches in step with it: the rings are in memory mapped past the caches, the
 * frames' buffers are cleaned and dropped by hand.
 *
 *   bcm=N      how far to go: 1 the port's clocks and pins are looked at, 2 the link, 3 which chip it is, 4 its firmware
 *              runs and answers, 5 the station Darwin's Wi-Fi side sees, after a word on what it can and a scan of its own.
 *              0: nothing is touched.
 *   wifi=1     all of it, without that word
 *   bcm_log=1  what the firmware writes to its own console, to the log
 *   bcm_trial=ROUNDS   the chip started that often in each of several ways (trial() below), and no Wi-Fi
 *   bcm_way=BITS       one of those ways for good (WAY_..., the bits together)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/memory_types.h>

#include "bcm4375.h"
#include "board.h"
#include "cache.h"
#include "exynos_pcie.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#include "exynos_pins.h"

#define PIN_WLAN_POWER          EXYNOS_PIN(PINS_PERIC1, 0xe0, 4)        /* gpb0-4: the chip's Wi-Fi half is on */

#define TCM_AT                  EXYNOS_PCIE_MEMORY                      /* BAR 2 */
#define REGISTERS_AT            (EXYNOS_PCIE_MEMORY + 0x800000)         /* BAR 0 */
#define REGISTERS_SIZE          0x8000

/* the device's configuration space */
#define CONFIG_WINDOW           0x80
#define CONFIG_MEMORY_WINDOW    0x84
#define CONFIG_INTERRUPT        0x90
#define CONFIG_INTERRUPT_MASK   0x94

/* the PCI Express core, in BAR 0 */
#define PCIE_CORE               0x2000
#define CORE_CONFIG_ADDRESS     (PCIE_CORE + 0x120)
#define CORE_CONFIG_DATA        (PCIE_CORE + 0x124)
#define BELL_REQUESTS           (PCIE_CORE + ((way & WAY_OLD_BELLS) ? 0x140 : 0xa20))   /* "there is something in a ring" */
#define BELL_READY              (PCIE_CORE + ((way & WAY_OLD_BELLS) ? 0x144 : 0xa24))   /* "the rings are there" */
#define HANG_GUARD              (PCIE_CORE + 0x03c)                     /* a read of the chip's own bus given up after so long */
#define HANG_ERROR              (PCIE_CORE + 0x040)
#define HANG_ADDRESS            (PCIE_CORE + 0x044)
#define POWER                   (PCIE_CORE + 0xa0c)                     /* what of the chip is to stay on: asked for, and so */
#define POWER_ASKED(domains)    ((domains) << 8)
#define POWER_IS(domains)       ((domains) << 16)
#define POWER_BUS               3u                                      /* the PCI Express core, and the ARM's side of the bus */
#define MAILBOX                 (PCIE_CORE + 0xc30)
#define MAILBOX_MASK            (PCIE_CORE + 0xc34)
#define MAILBOX_BELLS           0xffffu

/* the chip's bus: every core has its registers and, beside them, a wrapper that clocks and resets it */
#define CHIPCOMMON              0x18000000u
#define EROM_POINTER            0xfcu
#define WRAPPER_CONTROL         0x408
#define CONTROL_CLOCK           (1u << 0)
#define CONTROL_GATED           (1u << 1)
#define CONTROL_HALT            (1u << 5)       /* the ARM does not run */
#define WRAPPER_RESET           0x800
#define CORE_ARM_CR4            0x83e
#define CORE_PCIE2              0x83c
#define CORE_WLAN               0x812
#define RAM_BASE                0x170000u       /* (the BCM4369's family) */

/* what the firmware leaves for us: the address is in the last word of its memory once it runs */
#define SHARED_FLAGS            0
#define SHARED_TRAP             4
#define SHARED_CONSOLE          20
#define SHARED_MOST_RECEIVE     34
#define SHARED_RECEIVE_OFFSET   36
#define SHARED_TO_CHIP          40
#define SHARED_TO_HOST          44
#define SHARED_RINGS            48
#define SHARED_SCRATCH_LENGTH   52
#define SHARED_SCRATCH          56
#define SHARED_FLAGS2           80
#define SHARED_HOST_CAN         84
#define SHARED_HOST_CAN2        112
#define FLAG_INDEX_2_BYTES      (1u << 20)
#define FLAG_HOST_READY         (1u << 28)
#define CAN_HOST_READY          0x400u
#define CAN_NO_WAKE_LINE        0x1000u         /* (it has no wire of ours to be woken by before it sleeps) */

/* the messages */
#define MSG_FLOW_CREATE         0x03
#define MSG_FLOW_CREATED        0x04
#define MSG_FLOW_DELETE         0x05
#define MSG_FLOW_DELETED        0x06
#define MSG_REQUEST             0x09
#define MSG_ANSWER_BUFFER       0x0b
#define MSG_ANSWER              0x0c
#define MSG_EVENT_BUFFER        0x0d
#define MSG_EVENT               0x0e
#define MSG_SEND                0x0f
#define MSG_SENT                0x10
#define MSG_RECEIVE_BUFFER      0x11
#define MSG_RECEIVED            0x12

struct address { uint32_t low, high; };
struct head { uint8_t type, interface, flags, epoch; uint32_t id; };
struct request { struct head h; uint32_t command; uint16_t number, in_length, out_length, pad[3]; struct address in; uint32_t pad2[2]; };
struct control_buffer { struct head h; uint16_t length, pad[3]; struct address at; uint32_t pad2[4]; };
struct receive_buffer { struct head h; uint16_t meta_length, length; uint32_t pad; struct address meta, at; };
struct send { struct head h; uint8_t header[14], flags, segments; struct address meta, at; uint16_t meta_length, length; uint32_t pad; };
struct flow_create {
	struct head h;
	uint8_t to[6], from[6], tid, if_flags;
	uint16_t flow;
	uint8_t tc, priority;
	uint16_t vector, items, item_size;
	struct address at;
};
struct flow_delete { struct head h; uint16_t flow, reason; uint32_t pad[7]; };
struct answer { struct head h; int16_t status; uint16_t flow, length, number; uint32_t command, pad; };
struct event { struct head h; int16_t status; uint16_t flow, length, number, pad[4]; };
struct sent { struct head h; int16_t status; uint16_t flow, meta_length, result; };
struct received { struct head h; int16_t status; uint16_t flow, meta_length, length, offset, flags; uint32_t rx[2], pad; };
_Static_assert(sizeof(struct request) == 40 && sizeof(struct control_buffer) == 40 && sizeof(struct flow_create) == 40 &&
    sizeof(struct flow_delete) == 40 && sizeof(struct receive_buffer) == 32 && sizeof(struct send) == 48, "a message's size");

struct ring {
	volatile uint8_t *items;
	uint64_t physical;
	uint16_t count, size;
	uint16_t write, read;
	uint32_t write_at, read_at;             /* the indices, in the chip's memory */
	uint8_t epoch;
};
enum { TO_CONTROL, TO_RECEIVE, FROM_CONTROL, FROM_SEND, FROM_RECEIVE, RINGS };
static struct ring rings[RINGS], flow;
static const struct { uint16_t count, size, size_before_7; } ring_shape[RINGS] = {
	{ 64, 40, 40 }, { 1024, 32, 32 }, { 64, 24, 24 }, { 1024, 24, 16 }, { 1024, 40, 32 },
};
#define FLOW_ITEMS              512
#define FLOW_FIRST              2               /* the number of the first ring for frames */

#define ID_REQUEST              0xfffeu
#define ID_ANSWER               0x10000u
#define ID_EVENT                0x20000u
#define ID_RECEIVE              0x30000u
#define ID_SEND                 0x40000u
#define ANSWERS                 8
#define EVENTS                  32
#define CONTROL_BUFFER          8192u
#define REQUEST_BUFFER          8192u
#define REQUEST_MOST            1518u           /* what of a request's buffer the firmware reads */
#define RECEIVE_BUFFERS         512
#define SEND_BUFFERS            512
#define FRAME_BUFFER            2048u

static vm_offset_t registers, tcm;
static uint32_t tcm_size, window_at, ram_size, shared, shared_version, most_receive, receive_offset;
static uint32_t arm_registers, arm_wrapper, pcie_revision, chip_revision;
static unsigned stage;

/* the ways of going about the first messages, tried against each other by bcm_trial= */
#define WAY_OLD_BELLS           1u      /* the bells at 0x140, not those at 0xa20 */
#define WAY_NO_POWER            2u      /* the chip is not asked to keep its bus on */
#define WAY_QUIET               4u      /* 100 ms of silence after "ready" */
#define WAY_TOGETHER            8u      /* buffers are given many at a time: one index, one bell */
#define WAY_NO_READY            16u     /* "ready" neither promised nor rung */
#define WAY_GUARD               32u     /* the chip's own guard against a bus that hangs */
static unsigned way;
static uint32_t index_size, flow_write_at, flow_read_at;

/* memory the chip reads and writes: one piece past the caches for rings and control, one with them for frames */
static uint8_t *uncached;
static uint64_t uncached_physical;
static size_t uncached_used;
#define UNCACHED_SIZE           (1024u * 1024)
static uint8_t *frames;
static uint64_t frames_physical;
#define FRAMES_SIZE             ((RECEIVE_BUFFERS + SEND_BUFFERS) * FRAME_BUFFER)
static uint8_t *request_buffer, *answer_buffers, *event_buffers;
static uint64_t request_physical, answer_physical, event_physical;

static LCK_GRP_DECLARE(bcm_group, "hakios_bcm4375");
static LCK_MTX_DECLARE(request_lock, &bcm_group);       /* one request at a time */
static LCK_MTX_DECLARE(ring_lock, &bcm_group);          /* the rings we write to */
static LCK_MTX_DECLARE(send_lock, &bcm_group);          /* the ring of frames and its buffers */

static struct { volatile int done; int16_t status; uint16_t length, number; uint32_t id; } answered;
static uint16_t request_number;
static int refusal;
static volatile uint32_t bell_count, bell;
static volatile int flow_state;                         /* 0 none, 1 asked for, 2 open, -1 refused */
static uint16_t send_free[SEND_BUFFERS], send_free_count, receive_posted;
static uint64_t sent_frames, received_frames, dropped_frames;
static bool running, gone, console_wanted;        /* the firmware runs; the chip answers nothing any more */
static const char *doing = "";                    /* at what, for the log */
static uint32_t console_read;
static bool runner;                             /* bcm_runs() does */
static bool settled;                            /* it has answered once, or will not */

/* ---- the chip's bus ---- */

static vm_offset_t
window(uint32_t address)
{
	if ((address & ~0xfffu) != window_at) {
		window_at = address & ~0xfffu;
		exynos_pcie_config_set(CONFIG_WINDOW, window_at);
		(void)exynos_pcie_config(CONFIG_WINDOW);
	}
	return registers + (address & 0xfff);
}

static uint32_t
bus_read(uint32_t address)
{
	return rd(window(address));
}

static void
bus_write(uint32_t address, uint32_t value)
{
	wr(window(address), value);
}

/*
 * Whether a read of all ones is an answer: a chip that has gone silent gives that for everything, its number included, each
 * read holding up the processor for the 50 ms the port waits. From the first of them on it is not asked again.
 */
static uint32_t
all_ones(uint32_t address, uint32_t is)
{
	if (!gone && exynos_pcie_config(0) == 0xffffffff) {
		gone = true;
		hakios_say("bcm4375: SILENT at %#x (%s)\n", address, doing);
		thread_wakeup((event_t)&gone);
	}
	return is;
}

static uint32_t
tcm_read(uint32_t address)
{
	uint32_t is = gone ? 0xffffffffu : rd(tcm + address);

	return is == 0xffffffffu ? all_ones(address, is) : is;
}

static uint8_t
tcm_read_byte(uint32_t address)
{
	uint8_t is = gone ? 0xff : *(volatile uint8_t *)(tcm + address);

	return is == 0xff ? (uint8_t)all_ones(address, is) : is;
}

/*
 * Written: nor is a silent chip written to. A write to it is held up as long as a read, and with it every other processor's
 * way to any device: a thousand of them, the first messages, were 50 s of a start in which nothing else came to run.
 */
static void
tcm_write(uint32_t address, uint32_t value)
{
	if (!gone) {
		wr(tcm + address, value);
	}
}

/* Its registers, while it runs. */
static uint32_t
register_read(uint32_t reg)
{
	uint32_t is = gone ? 0xffffffffu : rd(registers + reg);

	return is == 0xffffffffu ? all_ones(reg, is) : is;
}

static void
register_write(uint32_t reg, uint32_t value)
{
	if (!gone) {
		wr(registers + reg, value);
	}
}

static uint32_t
tcm_read_index(uint32_t address)
{
	uint16_t is = gone ? 0xffff : *(volatile uint16_t *)(tcm + address);

	return is == 0xffff ? all_ones(address, is) : is;
}

static void
tcm_write_index(uint32_t address, uint16_t value)
{
	if (!gone) {
		*(volatile uint16_t *)(tcm + address) = value;
	}
}

/*
 * The chip turns its own bus off when it has nothing to do, within milliseconds of the firmware's start: what is written
 * to its memory then is lost, and what is read is all ones. Asked for here, it stays on.
 */
static bool
bus_stays_on(void)
{
	uint32_t is = rd(registers + POWER);

	if ((is & POWER_ASKED(POWER_BUS)) != POWER_ASKED(POWER_BUS)) {
		wr(registers + POWER, is | POWER_ASKED(POWER_BUS));
	}
	for (unsigned i = 0; i < 1000; i++) {
		is = rd(registers + POWER);
		if ((is & POWER_IS(POWER_BUS)) == POWER_IS(POWER_BUS)) {
			return true;
		}
		spin_us(10);
	}
	hakios_say("bcm4375: ITS BUS DOES NOT STAY ON: %#x\n", is);
	return false;
}

static void
tcm_put(uint32_t address, const uint8_t *from, size_t length)
{
	for (size_t i = 0; i < length; i += 4) {
		uint32_t word = 0;

		memcpy(&word, from + i, length - i < 4 ? length - i : 4);
		tcm_write(address + (uint32_t)i, word);
	}
}

/* ---- finding out what is there ---- */

/* The device's memory given its places; true: both windows are as big as they are thought to be. */
static bool
place_memory(void)
{
	uint32_t size[6];

	exynos_pcie_config_set(0x04, exynos_pcie_config(0x04) & ~0xffffu);
	for (unsigned bar = 0; bar < 6; bar++) {
		exynos_pcie_config_set(0x10 + bar * 4, 0xffffffff);
		size[bar] = exynos_pcie_config(0x10 + bar * 4);
	}
	tcm_size = ~(size[2] & ~0xfu) + 1;
	hakios_say("bcm4375: its windows ask for %#x (%#x) of registers and %#x (%#x) of memory\n", ~(size[0] & ~0xfu) + 1, size[0],
	    tcm_size, size[2]);
	for (unsigned bar = 0; bar < 6; bar++) {
		exynos_pcie_config_set(0x10 + bar * 4, bar == 0 ? REGISTERS_AT : bar == 2 ? TCM_AT : 0);
	}
	exynos_pcie_config_set(0x04, (exynos_pcie_config(0x04) & ~0xffffu) | 0x6);      /* memory, and it may read ours */
	if (tcm_size == 0 || tcm_size > 0x800000 || (~(size[0] & ~0xfu) + 1) < REGISTERS_SIZE) {
		hakios_say("bcm4375: NOT THE WINDOWS EXPECTED\n");
		return false;
	}
	if (registers == 0) {
		registers = ml_io_map(REGISTERS_AT, REGISTERS_SIZE);
		tcm = ml_io_map(TCM_AT, tcm_size);
	}
	return registers != 0 && tcm != 0;
}

/*
 * The table of the chip's cores (its "enumeration ROM"): for each a pair of words that say what it is, then what lies
 * where. Of those the first block of registers of 4 KB is the core's, the first of the wrapper's kind its wrapper.
 */
static bool
cores_find(void)
{
	uint32_t at = bus_read(CHIPCOMMON + EROM_POINTER), id = 0, revision = 0, base = 0, wrapper = 0;
	bool masters = false;

	for (unsigned i = 0; i < 1024; i++, at += 4) {
		uint32_t word = bus_read(at), kind = word & 0xf;

		if (word == 0xffffffff) {
			break;
		}
		if (kind == 0xf || kind == 0x1) {
			if (id != 0) {
				hakios_say("bcm4375: core %#x revision %u at %#x, wrapper %#x\n", id, revision, base, wrapper);
				if (id == CORE_ARM_CR4) {
					arm_registers = base;
					arm_wrapper = wrapper;
				} else if (id == CORE_PCIE2) {
					pcie_revision = revision;
				}
				id = 0;
			}
			if (kind == 0xf) {
				return arm_wrapper != 0;
			}
			id = word >> 8 & 0xfff;
			at += 4;
			word = bus_read(at);
			revision = word >> 24;
			masters = (word >> 14 & 0x1f) != 0;
			base = wrapper = 0;
		} else if ((kind & ~8u) == 0x5 && id != 0) {
			unsigned type = word >> 6 & 3, size = word >> 4 & 3;

			if (kind & 8) {
				at += 4;                /* (the address' upper half) */
			}
			if (size == 3) {
				uint32_t more = bus_read(at += 4);

				if (more & 8) {
					at += 4;
				}
			} else if (size == 0) {
				if (base == 0 && type == 0) {
					base = word & 0xfffff000;
				}
				if (wrapper == 0 && type == (masters ? 3 : 2)) {
					wrapper = word & 0xfffff000;
				}
			}
		}
	}
	return false;
}

/*
 * The settings for the module the chip is in: Samsung buys two, Murata's and Semco's, and what the maker wrote into the
 * chip's fuses has the board's type (tag 0x1b), which each settings file names as well ("boardtype=").
 */
static const char *
module_settings(void)
{
	char text[160];
	size_t size = sizeof(text);
	uint32_t board = 0;
	uint32_t fuses = bus_read(0x18010324), rail = bus_read(0x18012618);
	uint8_t raw[88];
	size_t used = 0;

	bus_write(0x18010324, 0x00fa0000);
	bus_write(0x18012618, 0x0e4fffff);
	(void)bus_read(0x18012618);
	for (unsigned i = 0; i < sizeof(raw); i += 4) {
		uint32_t word = bus_read(0x18011120 + i);

		memcpy(raw + i, &word, 4);
	}
	bus_write(0x18010324, fuses);
	bus_write(0x18012618, rail);
	(void)bus_read(0x18012618);
	text[0] = 0;
	/* (not the whole of it: the module's own address is in there) */
	for (unsigned i = 0; i + 2 < sizeof(raw) && raw[i] == 0x80 && raw[i + 1] != 0; i += 2u + raw[i + 1]) {
		unsigned tag = raw[i + 2], length = raw[i + 1];

		if (tag == 0x1b && length >= 3 && i + 4 < sizeof(raw)) {
			board = (uint32_t)raw[i + 3] | (uint32_t)raw[i + 4] << 8;
		}
		if (tag == 0x81 || tag == 0x1b) {
			used += (size_t)snprintf(text + used, size - used, "%s%02x:", used == 0 ? "" : " ", tag);
			for (unsigned b = 1; b < length && i + 2 + b < sizeof(raw) && used + 3 < size; b++) {
				used += (size_t)snprintf(text + used, size - used, "%02x", raw[i + 2 + b]);
			}
		}
	}
	hakios_say("bcm4375: the module's fuses begin %02x %02x %02x; what they say of its make: %s\n", raw[0], raw[1], raw[2],
	    text[0] == 0 ? "nothing" : text);
	return board == 0x0891 ? "nvram.txt_1rh_es43_b1" : "nvram.txt_CS01_semco_b1";
}

/* ---- the firmware ---- */

static void
arm_reset(uint32_t before, uint32_t after)
{
	if ((bus_read(arm_wrapper + WRAPPER_RESET) & 1) == 0) {
		bus_write(arm_wrapper + WRAPPER_CONTROL, before | CONTROL_GATED | CONTROL_CLOCK);
		(void)bus_read(arm_wrapper + WRAPPER_CONTROL);
		bus_write(arm_wrapper + WRAPPER_RESET, 1);
		spin_us(20);
	}
	bus_write(arm_wrapper + WRAPPER_CONTROL, after | CONTROL_GATED | CONTROL_CLOCK);
	(void)bus_read(arm_wrapper + WRAPPER_CONTROL);
	for (unsigned i = 0; i < 50 && (bus_read(arm_wrapper + WRAPPER_RESET) & 1) != 0; i++) {
		bus_write(arm_wrapper + WRAPPER_RESET, 0);
		spin_us(50);
	}
	bus_write(arm_wrapper + WRAPPER_CONTROL, after | CONTROL_CLOCK);
	(void)bus_read(arm_wrapper + WRAPPER_CONTROL);
}

/* The size of the ARM's memory, by its banks. */
static uint32_t
ram_measure(void)
{
	uint32_t banks = bus_read(arm_registers + 4), total = 0;

	for (unsigned i = 0; i < (banks & 0xf) + (banks >> 4 & 0xf); i++) {
		uint32_t bank;

		bus_write(arm_registers + 0x40, i);
		bank = bus_read(arm_registers + 0x44);
		total += ((bank & 0x7f) + 1) * ((bank & 0x200) ? 1024 : 8192);
	}
	return total;
}

/*
 * The settings of the module, from the maker's text ("name=value" lines) to what the firmware reads: the lines without
 * comments, each ended by a zero, one more at the end, a multiple of four bytes, and their length in a last word.
 */
static size_t
settings_pack(const uint8_t *text, size_t length, uint8_t *out, size_t room)
{
	size_t used = 0, words;
	uint32_t token;

	for (size_t i = 0; i < length;) {
		size_t from = i, to;

		while (i < length && text[i] != '\n' && text[i] != '\r' && text[i] != 0) {
			i++;
		}
		to = i++;
		while (from < to && (text[from] == ' ' || text[from] == '\t')) {
			from++;
		}
		while (to > from && (text[to - 1] == ' ' || text[to - 1] == '\t')) {
			to--;
		}
		if (from == to || text[from] == '#' || memchr(text + from, '=', to - from) == NULL || used + (to - from) + 10 > room) {
			continue;
		}
		memcpy(out + used, text + from, to - from);
		used += to - from;
		out[used++] = 0;
	}
	out[used++] = 0;
	while (used % 4 != 0) {
		out[used++] = 0;
	}
	words = used / 4;
	token = (uint32_t)(~words << 16) | (uint32_t)(words & 0xffff);
	memcpy(out + used, &token, 4);
	return used + 4;
}

static const uint8_t *
file(const char *name, uint64_t *size)
{
	const uint8_t *data = hakios_wifi_file(name, size);

	if (data == NULL) {
		hakios_say("bcm4375: NO fw/%s in the small image\n", name);
	}
	return data;
}

static bool
firmware_start(const char *settings_name)
{
	uint64_t length, settings_length;
	const uint8_t *code = file("bcmdhd_sta.bin_b1", &length), *text = file(settings_name, &settings_length);
	static uint8_t settings[16384];
	uint32_t first, token, last, begun, seed[2 + 32];
	size_t packed;

	if (code == NULL || text == NULL) {
		return false;
	}
	arm_reset(CONTROL_HALT, CONTROL_HALT);
	ram_size = ram_measure();
	hakios_say("bcm4375: %u KB of memory at %#x; the firmware has %llu bytes\n", ram_size / 1024, RAM_BASE, length);
	if (ram_size < length || RAM_BASE + ram_size > tcm_size) {
		return false;
	}
	begun = (uint32_t)now_us();
	tcm_put(RAM_BASE, code, (size_t)length);
	for (uint32_t i = 0; i < length / 4; i += 997) {
		uint32_t word;

		memcpy(&word, code + i * 4, 4);
		if (tcm_read(RAM_BASE + i * 4) != word) {
			hakios_say("bcm4375: the firmware DID NOT ARRIVE: %#x reads %#x, not %#x\n", RAM_BASE + i * 4,
			    tcm_read(RAM_BASE + i * 4), word);
			return false;
		}
	}
	packed = settings_pack(text, (size_t)settings_length, settings, sizeof(settings));
	last = RAM_BASE + ram_size - 4;
	tcm_put(RAM_BASE + ram_size - (uint32_t)packed, settings, packed);
	token = tcm_read(last);
	/* below them bytes nobody can guess, which it scatters its memory by, and how many they are */
	read_random(seed, 128);
	seed[32] = 128;
	seed[33] = 0xfeedc0de;
	tcm_put(RAM_BASE + ram_size - (uint32_t)packed - (uint32_t)sizeof(seed), (const uint8_t *)seed, sizeof(seed));
	memcpy(&first, code, 4);
	tcm_write(0, first);
	hakios_say("bcm4375: it is there after %u ms, with %lu bytes of settings (%s); started\n", ((uint32_t)now_us() - begun) / 1000,
	    (unsigned long)packed, settings_name);
	doing = "the firmware starts";
	if (!(way & WAY_NO_POWER)) {
		(void)bus_stays_on();
	}
	arm_reset(CONTROL_HALT, 0);
	for (unsigned i = 0; i < 500; i++) {
		shared = tcm_read(last);
		if (shared != token && shared != 0) {
			break;
		}
		sleep_ms(10);
	}
	if (shared == token || shared < RAM_BASE || shared > last) {
		hakios_say("bcm4375: THE FIRMWARE DOES NOT COME UP: %#x where its address would be\n", shared);
		return false;
	}
	return true;
}

/* What the firmware writes to its console, a line at a time. */
static void
console_show(void)
{
	static char line[200];
	static unsigned used;
	uint32_t console = tcm_read(shared + SHARED_CONSOLE), text, size, write;

	if (console < RAM_BASE || console >= RAM_BASE + ram_size) {
		return;
	}
	text = tcm_read(console + 8);
	size = tcm_read(console + 12);
	write = tcm_read(console + 16);
	if (text < RAM_BASE || size == 0 || size > 0x10000 || write >= size) {
		return;
	}
	for (unsigned n = 0; console_read != write && n < 4096; n++) {
		uint8_t c = tcm_read_byte(text + console_read);

		console_read = (console_read + 1) % size;
		if (c == '\r') {
			continue;
		}
		if (c != '\n') {
			line[used++] = c >= ' ' && c < 127 ? (char)c : '.';
		}
		if ((c == '\n' && used != 0) || used == sizeof(line) - 1) {
			line[used] = 0;
			hakios_say("bcm4375| %s\n", line);
			used = 0;
		}
	}
}

/* ---- the rings ---- */

static uint8_t *
piece(size_t size, uint64_t *physical)
{
	size_t at = (uncached_used + 63) & ~(size_t)63;

	if (at + size > UNCACHED_SIZE) {
		return NULL;
	}
	uncached_used = at + size;
	*physical = uncached_physical + at;
	return uncached + at;
}

static bool
memory_get(void)
{
	vm_offset_t cached, cached_frames;

	uncached_used = 0;
	if (uncached != NULL) {
		bzero(uncached, UNCACHED_SIZE);         /* (the chip is started again) */
		return true;
	}
	if (kmem_alloc_contig(kernel_map, &cached, UNCACHED_SIZE, 0xffff, 0, atop(0xffff), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc_contig(kernel_map, &cached_frames, FRAMES_SIZE, 0xffff, 0, atop(0xffff), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	hakios_cache_flush(cached, cached + UNCACHED_SIZE);
	hakios_cache_flush(cached_frames, cached_frames + FRAMES_SIZE);
	uncached_physical = kvtophys(cached);
	uncached = (uint8_t *)ml_io_map_unmappable((vm_offset_t)uncached_physical, UNCACHED_SIZE, VM_WIMG_WCOMB);
	frames = (uint8_t *)cached_frames;
	frames_physical = kvtophys(cached_frames);
	return uncached != NULL && exynos_pcie_memory(uncached_physical, UNCACHED_SIZE, true) &&
	    exynos_pcie_memory(frames_physical, FRAMES_SIZE, true);
}

static void
tcm_write_address(uint32_t at, uint64_t physical)
{
	tcm_write(at, (uint32_t)physical);
	tcm_write(at + 4, (uint32_t)(physical >> 32));
}

static bool
rings_make(void)
{
	uint32_t flags = tcm_read(shared + SHARED_FLAGS), info = tcm_read(shared + SHARED_RINGS), at, index[4], most[2], can;
	uint64_t scratch;

	shared_version = flags & 0xff;
	index_size = (flags & FLAG_INDEX_2_BYTES) ? 2 : 4;
	most_receive = tcm_read(shared + 32) >> 16;
	receive_offset = tcm_read(shared + SHARED_RECEIVE_OFFSET);
	at = tcm_read(info);
	for (unsigned i = 0; i < 4; i++) {
		index[i] = tcm_read(info + 4 + i * 4);          /* to the chip: write, read; from it: write, read */
	}
	most[0] = tcm_read(info + 52);
	most[1] = tcm_read(info + 56);
	hakios_say("bcm4375: IT RUNS: protocol %u, flags %#x %#x, %u buffers to receive into at most, frames %u in, %u rings of "
	    "frames, %u to it, %u from it\n", shared_version, flags, tcm_read(shared + SHARED_FLAGS2), most_receive, receive_offset,
	    most[0] & 0xffff, most[0] >> 16, most[1] & 0xffff);
	if (shared_version < 5 || shared_version > 7 || !memory_get()) {
		return false;
	}
	can = shared_version | CAN_NO_WAKE_LINE | ((flags & FLAG_HOST_READY) && !(way & WAY_NO_READY) ? CAN_HOST_READY : 0);
	tcm_write(shared + SHARED_HOST_CAN, can);
	tcm_write(shared + SHARED_HOST_CAN2, 0);
	for (unsigned i = 0; i < RINGS; i++) {
		struct ring *r = &rings[i];
		unsigned from_chip = i >= FROM_CONTROL, n = from_chip ? i - FROM_CONTROL : i;

		r->write = r->read = 0;
		r->epoch = 0;
		r->count = ring_shape[i].count;
		r->size = shared_version < 7 ? ring_shape[i].size_before_7 : ring_shape[i].size;
		if ((r->items = piece((size_t)r->count * r->size, &r->physical)) == NULL) {
			return false;
		}
		r->write_at = index[from_chip * 2] + n * index_size;
		r->read_at = index[from_chip * 2 + 1] + n * index_size;
		tcm_write_index(r->write_at, 0);
		tcm_write_index(r->read_at, 0);
		tcm_write(at + i * 16 + 4, (uint32_t)r->size << 16 | r->count);
		tcm_write_address(at + i * 16 + 8, r->physical);
	}
	flow.items = piece(FLOW_ITEMS * sizeof(struct send), &flow.physical);
	flow_write_at = index[0] + FLOW_FIRST * index_size;
	flow_read_at = index[1] + FLOW_FIRST * index_size;
	request_buffer = piece(REQUEST_BUFFER, &request_physical);
	answer_buffers = piece(ANSWERS * CONTROL_BUFFER, &answer_physical);
	event_buffers = piece(EVENTS * CONTROL_BUFFER, &event_physical);
	(void)piece(8, &scratch);
	if (event_buffers == NULL || flow.items == NULL) {
		return false;
	}
	tcm_write_address(shared + SHARED_SCRATCH, scratch);
	tcm_write(shared + SHARED_SCRATCH_LENGTH, 8);
	return true;
}

/* The next free item of a ring to the chip, cleared; NULL: it is full. With the ring's lock. */
static void *
ring_next(struct ring *r)
{
	uint16_t next = (uint16_t)((r->write + 1) % r->count);
	void *item = (void *)(uintptr_t)(r->items + (size_t)r->write * r->size);

	if (next == r->read) {
		r->read = (uint16_t)tcm_read_index(r->read_at);
		if (next == r->read) {
			return NULL;
		}
	}
	bzero(item, r->size);
	((struct head *)item)->epoch = r->epoch;
	r->epoch = (uint8_t)((r->epoch + 1) % 253);
	r->write = next;
	return item;
}

static void
ring_tell(struct ring *r)
{
	hakios_barrier();
	tcm_write_index(r->write_at, r->write);
	hakios_barrier();
	register_write(BELL_REQUESTS, 1);
}

/* How far the chip has written a ring of its own; false: not a number that can be. */
static bool
ring_look(struct ring *r)
{
	uint32_t write = tcm_read_index(r->write_at);

	if (write >= r->count) {
		hakios_say("bcm4375: a ring's index reads %#x\n", write);
		return false;
	}
	r->write = (uint16_t)write;
	return true;
}

static void
address_set(struct address *a, uint64_t physical)
{
	a->low = (uint32_t)physical;
	a->high = (uint32_t)(physical >> 32);
}

/* Buffers for answers or for events, given to the firmware: `count` from `id` on. */
static void
control_buffers_post(uint32_t id, unsigned count)
{
	struct control_buffer *b;

	lck_mtx_lock(&ring_lock);
	for (unsigned i = 0; i < count; i++, id++) {
		if ((b = ring_next(&rings[TO_CONTROL])) == NULL) {
			hakios_say("bcm4375: NO ROOM to give a buffer back (%#x)\n", id);
			break;
		}
		b->h.type = id >= ID_EVENT ? MSG_EVENT_BUFFER : MSG_ANSWER_BUFFER;
		b->h.id = id;
		b->length = CONTROL_BUFFER;
		address_set(&b->at, (id >= ID_EVENT ? event_physical : answer_physical) + (uint64_t)(id & 0xffff) * CONTROL_BUFFER);
	}
	ring_tell(&rings[TO_CONTROL]);
	lck_mtx_unlock(&ring_lock);
}

static void
receive_buffers_post(const uint32_t *ids, unsigned count)
{
	unsigned done = 0;

	lck_mtx_lock(&ring_lock);
	for (; done < count; done++) {
		struct receive_buffer *b = ring_next(&rings[TO_RECEIVE]);

		if (b == NULL) {
			break;
		}
		b->h.type = MSG_RECEIVE_BUFFER;
		b->h.id = ids[done];
		b->length = FRAME_BUFFER;
		address_set(&b->at, frames_physical + (uint64_t)(ids[done] & 0xffff) * FRAME_BUFFER);
	}
	if (done != 0) {
		ring_tell(&rings[TO_RECEIVE]);
	}
	lck_mtx_unlock(&ring_lock);
}

/* ---- what comes back ---- */

static void
event_arrived(const struct event *e)
{
	const uint8_t *b = event_buffers + (size_t)(e->h.id & 0xffff) * CONTROL_BUFFER;
	static uint8_t copy[CONTROL_BUFFER];
	size_t length = e->length < CONTROL_BUFFER ? e->length : CONTROL_BUFFER;
	struct bcm_event event;
	uint32_t data;

	if ((e->h.id & ~0xffffu) != ID_EVENT || (e->h.id & 0xffff) >= EVENTS) {
		return;
	}
	memcpy(copy, b, length);
	control_buffers_post(e->h.id, 1);
	/* an Ethernet frame of Broadcom's own type: 14 and 10 bytes of headers, 48 of what happened, then its details */
	if (length < 72 || copy[12] != 0x88 || copy[13] != 0x6c) {
		return;
	}
#define BE32(at) ((uint32_t)copy[at] << 24 | (uint32_t)copy[(at) + 1] << 16 | (uint32_t)copy[(at) + 2] << 8 | copy[(at) + 3])
	event.flags = (uint16_t)(copy[26] << 8 | copy[27]);
	event.type = BE32(28);
	event.status = BE32(32);
	event.reason = BE32(36);
	event.auth = BE32(40);
	data = BE32(44);
	event.address = copy + 48;
	event.data = copy + 72;
	event.length = data < length - 72 ? data : length - 72;
	bcm_sta_event(&event);
}

static void
control_messages(void)
{
	struct ring *r = &rings[FROM_CONTROL];

	if (!ring_look(r)) {
		return;
	}
	while (r->read != r->write) {
		uint8_t item[40];
		const struct head *h = (const struct head *)(const void *)item;

		memcpy(item, (const void *)(uintptr_t)(r->items + (size_t)r->read * r->size), r->size);
		r->read = (uint16_t)((r->read + 1) % r->count);
		tcm_write_index(r->read_at, r->read);
		switch (h->type) {
		case MSG_ANSWER: {
			const struct answer *a = (const void *)item;

			answered.status = a->status;
			answered.length = a->length;
			answered.number = a->number;
			answered.id = a->h.id;
			hakios_barrier();
			answered.done = 1;
			thread_wakeup((event_t)&answered);
			break;
		}
		case MSG_EVENT:
			event_arrived((const void *)item);
			break;
		case MSG_FLOW_CREATED:
			flow_state = ((const struct answer *)(const void *)item)->status == 0 ? 2 : -1;
			hakios_say("bcm4375: the ring for frames: %s\n", flow_state == 2 ? "open" : "REFUSED");
			thread_wakeup((event_t)&flow_state);
			break;
		case MSG_FLOW_DELETED:
			flow_state = 0;
			thread_wakeup((event_t)&flow_state);
			break;
		default:
			break;
		}
	}
}

static void
receive_messages(void)
{
	struct ring *r = &rings[FROM_RECEIVE];
	uint32_t ids[32];
	unsigned count = 0;

	if (!ring_look(r)) {
		return;
	}
	while (r->read != r->write) {
		struct received m;
		unsigned n;

		memcpy(&m, (const void *)(uintptr_t)(r->items + (size_t)r->read * r->size), sizeof(m) < r->size ? sizeof(m) : r->size);
		r->read = (uint16_t)((r->read + 1) % r->count);
		n = m.h.id & 0xffff;
		if (m.h.type == MSG_RECEIVED && (m.h.id & ~0xffffu) == ID_RECEIVE && n < RECEIVE_BUFFERS) {
			uint8_t *buffer = frames + (size_t)n * FRAME_BUFFER;
			size_t offset = m.offset != 0 ? m.offset : receive_offset;

			if (offset + m.length <= FRAME_BUFFER && m.length >= 14) {
				hakios_cache_invalidate((uintptr_t)buffer, (uintptr_t)buffer + offset + m.length);
				received_frames++;
				bcm_sta_frame(buffer + offset, m.length);
			}
			ids[count++] = m.h.id;
		}
		if (count == 32 || r->read == r->write) {
			tcm_write_index(r->read_at, r->read);
			receive_buffers_post(ids, count);
			count = 0;
			if (r->read == r->write && !ring_look(r)) {
				return;
			}
		}
	}
}

static void
send_messages(void)
{
	struct ring *r = &rings[FROM_SEND];
	unsigned done = 0;

	if (!ring_look(r) || r->read == r->write) {
		return;
	}
	lck_mtx_lock(&send_lock);
	while (r->read != r->write) {
		struct sent m;
		unsigned n;

		memcpy(&m, (const void *)(uintptr_t)(r->items + (size_t)r->read * r->size), sizeof(m));
		r->read = (uint16_t)((r->read + 1) % r->count);
		n = m.h.id & 0xffff;
		if (m.h.type == MSG_SENT && (m.h.id & ~0xffffu) == ID_SEND && n < SEND_BUFFERS && send_free_count < SEND_BUFFERS) {
			send_free[send_free_count++] = (uint16_t)n;
			done++;
		}
	}
	tcm_write_index(r->read_at, r->read);
	sent_frames += done;
	lck_mtx_unlock(&send_lock);
}

/* In interrupt context: the chip's line let go of, and the thread told. */
static void
rang(__unused void *context)
{
	register_write(MAILBOX_MASK, 0);
	bell_count++;
	bell = 1;
	thread_wakeup((event_t)&bell);
}

static void
bcm_runs(__unused void *parameter, __unused wait_result_t result)
{
	thread_set_thread_name(current_thread(), "wifi-bcm4375");
	for (;;) {
		uint32_t what = register_read(MAILBOX);

		bell = 0;
		if (gone || !running) {
			running = false;
			runner = false;
			thread_wakeup((event_t)&runner);
			thread_terminate(current_thread());
		}
		if (what != 0) {
			register_write(MAILBOX, what);
		}
		control_messages();
		receive_messages();
		send_messages();
		if (console_wanted) {
			console_show();
		}
		assert_wait_timeout((event_t)&bell, THREAD_UNINT, console_wanted ? 100 : 1000, NSEC_PER_MSEC);
		register_write(MAILBOX_MASK, MAILBOX_BELLS);
		if (bell != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- requests ---- */

int
bcm4375_refusal(void)
{
	return refusal;
}

int
bcm4375_command(uint32_t command, void *buffer, size_t length)
{
	struct request *q;
	int error = 0;
	unsigned n;

	if (!running) {
		return ENXIO;
	}
	if (length > CONTROL_BUFFER) {
		return EMSGSIZE;
	}
	lck_mtx_lock(&request_lock);
	answered.done = 0;
	memcpy(request_buffer, buffer, length);
	lck_mtx_lock(&ring_lock);
	if ((q = ring_next(&rings[TO_CONTROL])) == NULL) {
		lck_mtx_unlock(&ring_lock);
		lck_mtx_unlock(&request_lock);
		return ENOBUFS;
	}
	q->h.type = MSG_REQUEST;
	q->h.id = ID_REQUEST;
	q->command = command;
	q->number = ++request_number;
	q->in_length = (uint16_t)(length < REQUEST_MOST ? length : REQUEST_MOST);
	q->out_length = (uint16_t)length;
	address_set(&q->in, request_physical);
	ring_tell(&rings[TO_CONTROL]);
	lck_mtx_unlock(&ring_lock);
	for (unsigned waited = 0; answered.done == 0 && !gone && waited < 40; waited++) {
		assert_wait_timeout((event_t)&answered, THREAD_UNINT, 100, NSEC_PER_MSEC);
		if (answered.done != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	if (answered.done == 0) {
		hakios_say("bcm4375: NO ANSWER to request %u (%.30s); trap %#x, %u bells\n", command,
		    command >= WLC_GET_VAR && command <= WLC_SET_VAR ? (const char *)buffer : "", tcm_read(shared + SHARED_FLAGS) & 0x400,
		    bell_count);
		if (!gone) {
			exynos_pcie_errors();
		}
		for (unsigned i = 0; i < RINGS; i++) {
			hakios_say("bcm4375: ring %u at %#llx: %u written, %u read; the chip says %u, %u\n", i, rings[i].physical, rings[i].write,
			    rings[i].read, tcm_read_index(rings[i].write_at), tcm_read_index(rings[i].read_at));
		}
		error = ETIMEDOUT;
	} else {
		refusal = answered.status;
		n = answered.id & 0xffff;
		if ((answered.id & ~0xffffu) == ID_ANSWER && n < ANSWERS) {
			if (refusal == 0) {
				memcpy(buffer, answer_buffers + (size_t)n * CONTROL_BUFFER, answered.length < length ? answered.length : length);
			}
			control_buffers_post(answered.id, 1);
		}
		error = refusal == 0 ? 0 : EIO;
	}
	lck_mtx_unlock(&request_lock);
	return error;
}

static LCK_MTX_DECLARE(name_lock, &bcm_group);
static uint8_t named[CONTROL_BUFFER];

int
bcm4375_get(const char *name, void *value, size_t length)
{
	size_t name_length = strlen(name) + 1, whole = name_length > length ? name_length : length;
	int error;

	if (whole > sizeof(named)) {
		return EMSGSIZE;
	}
	lck_mtx_lock(&name_lock);
	bzero(named, whole);
	memcpy(named, name, name_length);
	if (name_length + length <= sizeof(named)) {
		/* (some take a value to ask by, after the name) */
		memcpy(named + name_length, value, length);
		whole = name_length + length;
	}
	error = bcm4375_command(WLC_GET_VAR, named, whole);
	if (error == 0) {
		memcpy(value, named, length);
	}
	lck_mtx_unlock(&name_lock);
	return error;
}

int
bcm4375_set(const char *name, const void *value, size_t length)
{
	size_t name_length = strlen(name) + 1;
	int error;

	if (name_length + length > sizeof(named)) {
		return EMSGSIZE;
	}
	lck_mtx_lock(&name_lock);
	memcpy(named, name, name_length);
	memcpy(named + name_length, value, length);
	error = bcm4375_command(WLC_SET_VAR, named, name_length + length);
	if (error == EIO) {
		hakios_say("bcm4375: \"%s\" is refused: %d\n", name, refusal);
	}
	lck_mtx_unlock(&name_lock);
	return error;
}

int
bcm4375_set_number(const char *name, uint32_t value)
{
	return bcm4375_set(name, &value, sizeof(value));
}

/* ---- frames to send ---- */

int
bcm4375_flow_open(const uint8_t access_point[6], const uint8_t own[6])
{
	struct flow_create *c;

	bcm4375_flow_close();
	lck_mtx_lock(&send_lock);
	flow.count = FLOW_ITEMS;
	flow.size = sizeof(struct send);
	flow.write = flow.read = 0;
	flow.write_at = flow_write_at;
	flow.read_at = flow_read_at;
	tcm_write_index(flow.write_at, 0);
	tcm_write_index(flow.read_at, 0);
	send_free_count = 0;
	for (unsigned i = 0; i < SEND_BUFFERS; i++) {
		send_free[send_free_count++] = (uint16_t)i;
	}
	lck_mtx_unlock(&send_lock);
	lck_mtx_lock(&ring_lock);
	flow_state = 1;
	if ((c = ring_next(&rings[TO_CONTROL])) != NULL) {
		c->h.type = MSG_FLOW_CREATE;
		memcpy(c->to, access_point, 6);
		memcpy(c->from, own, 6);
		c->flow = FLOW_FIRST;
		c->items = FLOW_ITEMS;
		c->item_size = sizeof(struct send);
		address_set(&c->at, flow.physical);
		ring_tell(&rings[TO_CONTROL]);
	}
	lck_mtx_unlock(&ring_lock);
	for (unsigned i = 0; i < 100 && flow_state == 1; i++) {
		sleep_ms(10);
	}
	return flow_state == 2 ? 0 : EIO;
}

void
bcm4375_flow_close(void)
{
	struct flow_delete *d;

	if (flow_state != 2) {
		return;
	}
	lck_mtx_lock(&ring_lock);
	flow_state = 3;
	if ((d = ring_next(&rings[TO_CONTROL])) != NULL) {
		d->h.type = MSG_FLOW_DELETE;
		d->flow = FLOW_FIRST;
		ring_tell(&rings[TO_CONTROL]);
	}
	lck_mtx_unlock(&ring_lock);
	for (unsigned i = 0; i < 100 && flow_state == 3; i++) {
		sleep_ms(10);
	}
	flow_state = 0;
}

bool
bcm4375_send(void *mbuf, const void *frame, size_t length)
{
	struct send *s;
	uint8_t *buffer;
	unsigned n;

	if (flow_state != 2 || !running || length < 14 || length > FRAME_BUFFER) {
		return false;
	}
	lck_mtx_lock(&send_lock);
	if (send_free_count == 0) {
		dropped_frames++;
		lck_mtx_unlock(&send_lock);
		return false;
	}
	n = send_free[send_free_count - 1];
	buffer = frames + (size_t)(RECEIVE_BUFFERS + n) * FRAME_BUFFER;
	if (mbuf == NULL) {
		memcpy(buffer, frame, length);
	}
	if ((mbuf != NULL && mbuf_copydata((mbuf_t)mbuf, 0, length, buffer) != 0) || (s = ring_next(&flow)) == NULL) {
		dropped_frames++;
		lck_mtx_unlock(&send_lock);
		return false;
	}
	send_free_count--;
	hakios_cache_clean((uintptr_t)buffer, (uintptr_t)buffer + length);
	s->h.type = MSG_SEND;
	s->h.id = ID_SEND | n;
	s->flags = 1;                                   /* an Ethernet frame */
	s->segments = 1;
	memcpy(s->header, buffer, 14);
	address_set(&s->at, frames_physical + (uint64_t)(RECEIVE_BUFFERS + n) * FRAME_BUFFER + 14);
	s->length = (uint16_t)(length - 14);
	ring_tell(&flow);
	lck_mtx_unlock(&send_lock);
	return true;
}

void
bcm4375_send_wait(unsigned ms)
{
	for (unsigned waited = 0; waited < ms && running && flow_state == 2 && send_free_count != SEND_BUFFERS; waited++) {
		sleep_ms(1);
	}
}

/* ---- from nothing to a firmware that answers ---- */

static bool powered;

static void
power(bool on)
{
	vm_offset_t level = PIN_BANK(PIN_WLAN_POWER) + BANK_LEVEL;

	wr(level, (rd(level) & ~(1u << PIN_OF(PIN_WLAN_POWER))) | (on ? 1u << PIN_OF(PIN_WLAN_POWER) : 0));
	exynos_pin_function(PIN_WLAN_POWER, PIN_OUTPUT);
	powered = on;
}

/*
 * The run's end (loader_return.c): interrupts off, one processor. The chip's rings and buffers are in memory that the
 * loader is about to use for something else: the chip loses its power, whatever it was doing.
 */
void
hakios_bcm4375_quiesce(void)
{
	if (powered) {
		gone = true;
		power(false);
	}
}

static bool
chip_start(void)
{
	uint32_t id;
	const char *settings;

	gone = false;
	doing = "the link";
	power(false);
	sleep_ms(20);
	power(true);
	sleep_ms(200);
	if (!exynos_pcie_start()) {
		return false;
	}
	id = exynos_pcie_config(0);
	hakios_say("bcm4375: on the link: vendor %#x, device %#x\n", id & 0xffff, id >> 16);
	if (stage < 3 || (id & 0xffff) != 0x14e4 || !place_memory()) {
		return false;
	}
	if (way & WAY_GUARD) {
		exynos_pcie_config_set(CONFIG_INTERRUPT_MASK, 1u << 16 | 1u << 2);
		wr(registers + HANG_GUARD, 1u << 31 | 0xau << 24 | 0x58000);
	}
	window_at = 1;
	id = bus_read(CHIPCOMMON);
	chip_revision = id >> 16 & 0xf;
	hakios_say("bcm4375: chip %#x revision %u (%#x)\n", id & 0xffff, chip_revision, id);
	if ((id & 0xffff) != 0x4375 || !cores_find()) {
		return false;
	}
	settings = module_settings();
	if (stage < 4) {
		return false;
	}
	/* (the memory window's size is latched when its register is written) */
	wr(registers + CORE_CONFIG_ADDRESS, 0x4e0);
	wr(registers + CORE_CONFIG_DATA, rd(registers + CORE_CONFIG_DATA));
	exynos_pcie_config_set(CONFIG_MEMORY_WINDOW, 0);
	if (!firmware_start(settings) || !rings_make()) {
		return false;
	}
	if (!(way & WAY_NO_POWER) && !bus_stays_on()) {
		return false;
	}
	return !gone;
}

/* The first messages: the firmware told that there are rings, buffers given to it, and one question. */
static bool
chip_talks(void)
{
	char version[160] = { 0 };
	unsigned each = (way & WAY_TOGETHER) ? 64 : 1;
	uint32_t ids[64], rest = 2;                     /* wifi_rest=: how deep the link to the chip may sleep */
	thread_t thread;

	doing = "the first messages";
	console_read = 0;
	running = runner = true;
	register_write(MAILBOX_MASK, 0);
	if (!exynos_pcie_interrupt(rang, NULL)) {
		hakios_say("bcm4375: no interrupt\n");
	}
	if (kernel_thread_start(bcm_runs, NULL, &thread) != KERN_SUCCESS) {
		running = runner = false;
		return false;
	}
	thread_deallocate(thread);
	if (!(way & WAY_NO_READY)) {
		register_write(BELL_READY, 1);
	}
	if (way & WAY_QUIET) {
		sleep_ms(100);
	}
	for (unsigned i = 0; i < ANSWERS; i += each) {
		control_buffers_post(ID_ANSWER | i, each < ANSWERS ? each : ANSWERS);
	}
	for (unsigned i = 0; i < EVENTS; i += each) {
		control_buffers_post(ID_EVENT | i, each < EVENTS ? each : EVENTS);
	}
	if (most_receive == 0 || most_receive > RECEIVE_BUFFERS) {
		most_receive = most_receive == 0 ? 255 : RECEIVE_BUFFERS;
	}
	for (uint32_t i = 0; i < most_receive && !gone;) {
		unsigned n = 0;

		while (n < each && i < most_receive) {
			ids[n++] = ID_RECEIVE | i++;
		}
		receive_buffers_post(ids, n);
	}
	doing = "its first answer";
	if (bcm4375_get("ver", version, sizeof(version)) != 0) {
		return false;
	}
	version[sizeof(version) - 1] = 0;
	for (char *p = version; *p != 0; p++) {
		if (*p == '\n') {
			*p = ' ';
		}
	}
	hakios_say("bcm4375: IT ANSWERS (%u bells): %s\n", bell_count, version);
	(void)PE_parse_boot_argn("wifi_rest", &rest, sizeof(rest));
	exynos_pcie_rest(rest);
	doing = "at work";
	return true;
}

/* Off again, and nobody left that would ask it something. */
static void
chip_stop(void)
{
	running = false;
	for (unsigned i = 0; i < 40 && runner; i++) {
		thread_wakeup((event_t)&bell);
		sleep_ms(50);
	}
	if (runner) {
		hakios_say("bcm4375: ITS THREAD DOES NOT END\n");
	}
	exynos_pcie_stop();
	power(false);
	flow_state = 0;
}

/*
 * bcm_trial=ROUNDS: the chip is started again and again, each of the ways in turn, and asked a few things at once and after
 * a rest; then what became of each. Nothing else of the Wi-Fi is started.
 */
static void
trial(unsigned rounds)
{
	static const uint8_t ways[] = { 0, WAY_OLD_BELLS | WAY_NO_POWER, WAY_QUIET, WAY_TOGETHER, WAY_NO_READY, WAY_GUARD,
		WAY_OLD_BELLS | WAY_NO_POWER | WAY_TOGETHER, WAY_OLD_BELLS | WAY_NO_POWER | WAY_TOGETHER | WAY_GUARD };
	enum { WAYS = sizeof(ways) };
	unsigned good[WAYS] = { 0 }, silent[WAYS] = { 0 };

	for (unsigned round = 0; round < rounds; round++) {
		for (unsigned w = 0; w < WAYS; w++) {
			char version[160];
			uint64_t began = now_us();
			bool fine;

			way = ways[w];
			fine = chip_start() && chip_talks();
			for (unsigned i = 0; i < 60 && fine; i++) {
				bzero(version, sizeof(version));
				fine = bcm4375_get("ver", version, sizeof(version)) == 0;
				if (i >= 50) {
					sleep_ms(20);
				}
			}
			good[w] += fine;
			silent[w] += gone;
			hakios_say("bcm4375: TRIAL %u way %#x: %s after %llu ms (%s)\n", round, way, fine ? "good" : gone ? "SILENT" : "BAD",
			    (now_us() - began) / 1000, doing);
			if (!fine && (way & WAY_GUARD)) {
				hakios_say("bcm4375: the guard: %#x, error %#x at %#x, interrupt %#x\n", rd(registers + HANG_GUARD),
				    rd(registers + HANG_ERROR), rd(registers + HANG_ADDRESS), exynos_pcie_config(CONFIG_INTERRUPT));
			}
			chip_stop();
		}
	}
	for (unsigned w = 0; w < WAYS; w++) {
		hakios_say("bcm4375: TRIAL way %#x: %u of %u good, %u silent\n", ways[w], good[w], rounds, silent[w]);
	}
}

/*
 * The chip's Bluetooth half is given its patch only once the Wi-Fi half has answered, or will not: in each of the 4 starts of
 * 18 in which the patch went in among the first messages here, the chip fell silent. (exynos_bt.c)
 */
bool
hakios_bcm4375_settled(void)
{
	return __atomic_load_n(&settled, __ATOMIC_ACQUIRE);
}

static void
settle(void)
{
	__atomic_store_n(&settled, true, __ATOMIC_RELEASE);
}

static void
start_ends(void)
{
	settle();
	thread_terminate(current_thread());
}

static void
start_runs(__unused void *parameter, __unused wait_result_t result)
{
	int32_t rounds = 0;
	bool fine = false, before = false;

	exynos_pcie_survey();
	if (stage < 2 || !exynos_pins_map()) {
		start_ends();
	}
	hakios_say("bcm4375: its power was %s\n", exynos_pin_level(PIN_WLAN_POWER) ? "on" : "off");
	(void)PE_parse_boot_argn("bcm_way", &way, sizeof(way));
	if (PE_parse_boot_argn("bcm_trial", &rounds, sizeof(rounds)) && rounds > 0) {
		stage = 4;
		trial((unsigned)rounds);
		start_ends();
	}
	for (;;) {
		for (unsigned i = 0; i < 8 && !fine; i++) {
			fine = chip_start() && chip_talks();
			if (!fine) {
				chip_stop();
				hakios_say("bcm4375: start %u came to nothing\n", i + 1);
				if (stage < 4) {
					break;
				}
			}
		}
		if (!fine || stage < 5) {
			break;
		}
		settle();
		if (before) {
			bcm_sta_again();
		} else {
			bcm_sta_start(stage == 5);
		}
		before = true;
		/* and should it fall silent at work: from the beginning, a second later */
		while (!gone) {
			assert_wait_timeout((event_t)&gone, THREAD_UNINT, 5, NSEC_PER_SEC);
			if (gone) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			}
			thread_block(THREAD_CONTINUE_NULL);
		}
		fine = false;
		chip_stop();
		sleep_ms(1000);
	}
	start_ends();
}

void
hakios_bcm4375_init(void)
{
	int32_t wanted = 0, on = 0;
	thread_t thread;

	(void)PE_parse_boot_argn("wifi", &on, sizeof(on));
	if (!PE_parse_boot_argn("bcm", &wanted, sizeof(wanted)) && on != 0) {
		wanted = 6;
	}
	if (wanted <= 0) {
		settle();
		return;
	}
	stage = (unsigned)wanted;
	on = 0;
	(void)PE_parse_boot_argn("bcm_log", &on, sizeof(on));
	console_wanted = on != 0;
	if (kernel_thread_start(start_runs, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "wifi-start");
		thread_deallocate(thread);
	} else {
		settle();
	}
}
