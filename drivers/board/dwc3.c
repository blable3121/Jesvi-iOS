/*
 * The USB port as a device, for a phone with a DesignWare DWC3: a serial port (usb_acm.h) that carries the kernel's log
 * out, from its first line, and takes a few commands. For a phone without a serial port, whose buttons nobody can press:
 *
 *   usb_gadget=N          how far to go: 1 only looks, 2 the PHY, 3 the controller, 4 a computer sees it, 5 the log
 *   recovery_after=S      the phone restarts into its recovery system once no program on a computer has had the port open
 *                         for S seconds (30 at least): a kernel that runs but that nobody reaches does not strand the phone
 *
 * Typed on the port: help, usb (the link's state), return (back to the loader), recovery.
 *
 * What the SoC has to do first is dwc3.h's struct dwc3_phy. A thread polls, no interrupt is taken: one transfer at a time
 * on an endpoint, one TRB a transfer, in one block of memory mapped without caching. On the way back to the loader
 * (hakios_usb_quiesce) what is left of the log goes out, then the controller is stopped: it writes to no memory after.
 *
 * The registers and the order of things are Linux's drivers/usb/dwc3 (core.c, gadget.c, ep0.c), as the iOS 16.5 port of
 * the Exynos phones ran them.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/memory_types.h>

#include "board.h"
#include "cache.h"
#include "dwc3.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "usb_acm.h"

extern void loader_return(void);
extern void loader_log_tap_set(void (*tap)(char c));

#define GSBUSCFG0               0xc100u
#define  GSBUSCFG0_BURSTS       (1u << 0 | 1u << 3)             /* INCR, INCR16 */
#define GSBUSCFG1               0xc104u
#define  GSBUSCFG1_PIPELINE     (3u << 8)
#define GCTL                    0xc110u
#define  GCTL_SCALEDOWN_MASK    (3u << 4)
#define  GCTL_SOFITPSYNC        (1u << 10)
#define  GCTL_PRTCAPDIR_MASK    (3u << 12)
#define  GCTL_HOST              (1u << 12)
#define  GCTL_DEVICE            (2u << 12)
#define GSNPSID                 0xc120u                         /* 5533xxxx DWC_usb3, 3331xxxx DWC_usb31 */
#define GUCTL                   0xc12cu
#define GUSB2PHYCFG             0xc200u
#define  GUSB2_SUSPHY           (1u << 6)
#define  GUSB2_ENBLSLPM         (1u << 8)
#define  GUSB2_U2_FREECLK       (1u << 30)
#define GUSB3PIPECTL            0xc2c0u
#define GEVNTADRLO              0xc400u
#define GEVNTADRHI              0xc404u
#define GEVNTSIZ                0xc408u
#define  GEVNTSIZ_INTMASK       (1u << 31)
#define GEVNTCOUNT              0xc40cu
#define  GEVNTCOUNT_MASK        0xfffcu
#define GFLADJ                  0xc630u
#define DCFG                    0xc700u
#define  DCFG_SPEED_MASK        7u                              /* 0: high speed */
#define  DCFG_ADDRESS_MASK      (0x7fu << 3)
#define  DCFG_LPM_CAP           (1u << 22)
#define DCTL                    0xc704u
#define  DCTL_U1U2_MASK         (0xfu << 9)
#define  DCTL_KEEP_CONNECT      (1u << 19)
#define  DCTL_CSFTRST           (1u << 30)
#define  DCTL_RUN_STOP          (1u << 31)
#define DEVTEN                  0xc708u
#define  DEVTEN_OURS            7u                              /* disconnect, reset, connect done */
#define DSTS                    0xc70cu
#define  DSTS_SPEED             7u                              /* 0: high */
#define  DSTS_HALTED            (1u << 22)
#define DALEPENA                0xc720u                         /* bit n: physical endpoint n is there */
#define DEP(p)                  (0xc800u + (uint32_t)(p) * 0x10u)
#define  DEPCMDPAR2             0x0u
#define  DEPCMDPAR1             0x4u
#define  DEPCMDPAR0             0x8u
#define  DEPCMD                 0xcu
#define  DEPCMD_ACTIVE          (1u << 10)
#define  DEPCMD_FORCE           (1u << 11)
#define  CMD_CONFIG             1u
#define  CMD_RESOURCE           2u
#define  CMD_STALL              4u
#define  CMD_CLEAR_STALL        5u
#define  CMD_START              6u
#define  CMD_END                8u
#define  CMD_START_CONFIG       9u
#define  CONFIG_MODIFY          (2u << 30)                      /* parameter 0 */
#define  CONFIG_COMPLETE        (1u << 8)                       /* parameter 1: events for a transfer's end ... */
#define  CONFIG_NOT_READY       (1u << 10)                      /* ... and for a host that asks before there is one */

#define TRB_SIZE_MASK           0x00ffffffu                     /* what was not moved, once it is done */
#define TRB_SETUP_PENDING(s)    (((s) >> 28 & 0xf) == 2)
#define TRB_OWNED               (1u << 0)                       /* by the controller */
#define TRB_ONLY                (1u << 1 | 1u << 10 | 1u << 11) /* the last; an event at its end, and at a short packet */
#define TRB_NORMAL              (1u << 4)
#define TRB_SETUP               (2u << 4)
#define TRB_STATUS2             (3u << 4)
#define TRB_STATUS3             (4u << 4)
#define TRB_DATA                (5u << 4)

#define EVENT_COMPLETE          1u                              /* an endpoint's */
#define EVENT_NOT_READY         3u
#define EVENT_DISCONNECT        0u                              /* the device's */
#define EVENT_RESET             1u
#define EVENT_CONNECTED         2u

/* physical endpoints: an endpoint's number times two, plus one for IN */
enum { EP0_OUT, EP0_IN, BULK_OUT, BULK_IN, NOTIFY = 5, ENDPOINTS };
#define BULK_MASK               (1u << BULK_OUT | 1u << BULK_IN | 1u << NOTIFY)

/* the memory the controller reads and writes */
#define DMA_SIZE                0x8000u
#define DMA_EVENTS              0x0000u
#define EVENTS_SIZE             0x1000u
#define DMA_TRB(p)              (0x1000u + (uint32_t)(p) * 64u)
#define DMA_EP0                 0x2000u
#define DMA_OUT                 0x2400u                         /* 512 bytes */
#define DMA_IN                  0x4000u
#define IN_SIZE                 0x4000u

#define RING_SIZE               (1u << 20)                      /* the log on its way out; a power of two */
#define DRAIN_MS                1000                            /* on the way back, for what is left of it */
#define HOLD_MS                 10000                           /* after a reset, for a program to open the port */
#define SILENT_RESETS           4                               /* bus resets without a request after them: start again */

struct trb {
	uint32_t low, high, size, control;
};

static const struct dwc3_phy *phy;
static uint32_t steps, recovery_after;
static vm_offset_t regs;
static volatile uint8_t *dma;
static uint64_t dma_pa;
static uint32_t event_at;
static struct { bool active; uint32_t resource, len; } endpoint[ENDPOINTS];

static struct acm acm;
static enum { EP0_IDLE, EP0_REQUEST, EP0_DATA_STAGE, EP0_WAIT, EP0_STATUS_STAGE } ep0;
static bool ep0_in, ep0_had_data;
static uint16_t ep0_len;
static int ep0_status, ep0_asked;       /* the endpoint the status stage is for; the one the host asked for it on */

static char *ring;
static uint32_t ring_in, ring_out, ring_lost;
static char typed[64];
static uint32_t typed_len;

static bool running, stopped;           /* the pull-up is on; the way back to the loader has been here */
static uint32_t busy;                   /* the thread, or the way back, has the controller */
static bool want_return;
static uint32_t resets_unanswered;
static uint64_t resets, requests, sent, hold_until, restart_at, last_open;

static uint64_t
ms_since(uint64_t then)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - then, &ns);
	return ns / NSEC_PER_MSEC;
}

static uint64_t
ms_from_now(uint32_t ms)
{
	uint64_t at;

	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &at);
	return at;
}

static uint32_t
reg(uint32_t offset)
{
	return rd(regs + offset);
}

static void
set_reg(uint32_t offset, uint32_t clear, uint32_t set)
{
	wr(regs + offset, (rd(regs + offset) & ~clear) | set);
}

/* ---- the log on its way out: filled under the log's lock, emptied by the poll ---- */

static void
tap(char c)
{
	uint32_t in = ring_in;

	if (in - os_atomic_load(&ring_out, acquire) >= RING_SIZE) {
		ring_lost++;
		return;
	}
	ring[in % RING_SIZE] = c;
	os_atomic_store(&ring_in, in + 1, release);
}

/* ---- endpoints ---- */

static int
command(int p, uint32_t what, uint32_t p0, uint32_t p1, uint32_t *answer)
{
	uint32_t v = 0;

	wr(regs + DEP(p) + DEPCMDPAR2, 0);
	wr(regs + DEP(p) + DEPCMDPAR1, p1);
	wr(regs + DEP(p) + DEPCMDPAR0, p0);
	wr(regs + DEP(p) + DEPCMD, what | DEPCMD_ACTIVE);
	for (int us = 0; us < 5000; us++) {
		v = reg(DEP(p) + DEPCMD);
		if (!(v & DEPCMD_ACTIVE)) {
			if (answer != NULL) {
				*answer = v;
			}
			if ((v >> 12 & 0xf) != 0) {
				hakios_say("usb: endpoint %d, command %u: refused (%x)\n", p, what & 0xf, v >> 12 & 0xf);
				return EIO;
			}
			return 0;
		}
		delay(1);
	}
	hakios_say("usb: endpoint %d, command %u: no answer in 5 ms (%08x)\n", p, what & 0xf, v);
	return ETIMEDOUT;
}

static int
transfer(int p, uint32_t where, uint32_t len, uint32_t kind)
{
	volatile struct trb *t = (volatile struct trb *)(dma + DMA_TRB(p));
	uint64_t at = dma_pa + where, trb = dma_pa + DMA_TRB(p);
	uint32_t answer = 0;

	t->low = (uint32_t)at;
	t->high = (uint32_t)(at >> 32);
	t->size = len;
	t->control = kind | TRB_ONLY | TRB_OWNED;
	hakios_barrier();
	if (command(p, CMD_START, (uint32_t)(trb >> 32), (uint32_t)trb, &answer) != 0) {
		return EIO;
	}
	endpoint[p].active = true;
	endpoint[p].resource = answer >> 16 & 0x7f;
	endpoint[p].len = len;
	return 0;
}

static void
transfer_end(int p)
{
	if (endpoint[p].active) {
		(void)command(p, CMD_END | DEPCMD_FORCE | endpoint[p].resource << 16, 0, 0, NULL);
		delay(100);
		endpoint[p].active = false;
	}
}

/* TYPE: 0 control, 2 bulk, 3 interrupt */
static int
configure(int p, uint32_t type, uint32_t packet, bool again)
{
	uint32_t p0 = type << 1 | packet << 3 | (p & 1 ? (uint32_t)p >> 1 << 17 : 0) | (again ? CONFIG_MODIFY : 0);
	uint32_t p1 = CONFIG_COMPLETE | (uint32_t)p << 25 | (type == 0 ? CONFIG_NOT_READY : 0) |
	    (type == 3 && acm.high_speed ? 8u << 16 : 0);

	return command(p, CMD_CONFIG, p0, p1, NULL);
}

/* ---- the serial port's endpoints ---- */

static uint32_t
bulk_packet(void)
{
	return acm.high_speed ? 512 : 64;
}

static void
bulk_down(void)
{
	transfer_end(BULK_OUT);
	transfer_end(BULK_IN);
	set_reg(DALEPENA, BULK_MASK, 0);
}

static void
bulk_listen(void)
{
	if (steps >= 5 && acm.config != 0 && !(acm.halted & 1) && !endpoint[BULK_OUT].active) {
		(void)transfer(BULK_OUT, DMA_OUT, bulk_packet(), TRB_NORMAL);
	}
}

static void
bulk_up(void)
{
	if (configure(BULK_OUT, 2, bulk_packet(), false) == 0 && configure(BULK_IN, 2, bulk_packet(), false) == 0 &&
	    configure(NOTIFY, 3, 16, false) == 0) {
		set_reg(DALEPENA, 0, BULK_MASK);
		bulk_listen();
	}
}

/*
 * The next piece of the log. After a reset it waits a while for a program to have the port open: what a computer takes
 * before that it throws away.
 */
static void
send_log(void)
{
	uint32_t n = 0, at = ring_out, in, lost;

	if (steps < 5 || acm.config == 0 || endpoint[BULK_IN].active || (acm.halted & 2)) {
		return;
	}
	if (!(acm.lines & 1) && mach_absolute_time() < hold_until) {
		return;
	}
	hold_until = 0;
	lost = os_atomic_xchg(&ring_lost, 0, relaxed);
	if (lost != 0) {
		char note[48];

		snprintf(note, sizeof(note), "\r\n[usb: %u bytes of the log lost]\r\n", lost);
		for (; note[n] != 0; n++) {
			dma[DMA_IN + n] = (uint8_t)note[n];
		}
	}
	in = os_atomic_load(&ring_in, acquire);
	for (; at != in && n + 2 <= IN_SIZE; at++) {
		if (ring[at % RING_SIZE] == '\n') {
			dma[DMA_IN + n++] = '\r';
		}
		dma[DMA_IN + n++] = (uint8_t)ring[at % RING_SIZE];
	}
	if (n != 0 && transfer(BULK_IN, DMA_IN, n, TRB_NORMAL) == 0) {
		os_atomic_store(&ring_out, at, release);
	}
}

/* ---- the commands ---- */

static void
to_recovery(const char *why)
{
	if (phy->recovery == NULL) {
		hakios_say("usb: %s: this kernel does not know how this phone restarts into recovery\n", why);
		return;
	}
	hakios_say("usb: %s: the phone restarts into recovery\n", why);
	phy->recovery();
	hakios_say("usb: ... it did not\n");
}

static void
typed_line(void)
{
	hakios_say("usb> %s\n", typed);
	if (strcmp(typed, "usb") == 0) {
		hakios_say("usb: %s speed, %llu resets, %llu requests, %llu bytes of the log sent, DSTS %08x\n",
		    acm.high_speed ? "high" : "full", (unsigned long long)resets, (unsigned long long)requests, (unsigned long long)sent, reg(DSTS));
	} else if (strcmp(typed, "return") == 0) {
		want_return = true;
	} else if (strcmp(typed, "recovery") == 0) {
		to_recovery("asked");
	} else {
		hakios_say("usb: help, usb (the link), return (to the loader), recovery (restart into it)\n");
	}
}

static void
typed_char(char c)
{
	if (c == '\r' || c == '\n') {
		if (typed_len != 0) {
			typed[typed_len] = 0;
			typed_len = 0;
			typed_line();
		}
	} else if (c == 8 || c == 127) {
		typed_len -= typed_len != 0;
	} else if (c >= ' ' && c < 127 && typed_len + 1 < sizeof(typed)) {
		typed[typed_len++] = c;
	}
}

static void
bulk_done(int p)
{
	uint32_t left = ((volatile struct trb *)(dma + DMA_TRB(p)))->size & TRB_SIZE_MASK, len = endpoint[p].len;
	uint32_t done = len > left ? len - left : 0;

	if (p == BULK_IN) {
		sent += done;
		send_log();
	} else if (p == BULK_OUT) {
		for (uint32_t i = 0; i < done; i++) {
			typed_char((char)dma[DMA_OUT + i]);
		}
		bulk_listen();
	}
}

/* ---- endpoint 0 ---- */

static void
ep0_listen(void)
{
	ep0_status = ep0_asked = -1;
	ep0 = transfer(EP0_OUT, DMA_EP0, 8, TRB_SETUP) == 0 ? EP0_REQUEST : EP0_IDLE;
}

static void
ep0_stall(void)
{
	(void)command(EP0_OUT, CMD_STALL, 0, 0, NULL);
	ep0_listen();
}

/* the status stage, once the host has asked for it */
static void
ep0_try_status(void)
{
	if (ep0 == EP0_WAIT && ep0_asked == ep0_status) {
		ep0 = EP0_STATUS_STAGE;
		if (transfer(ep0_status, DMA_EP0, 0, ep0_had_data ? TRB_STATUS3 : TRB_STATUS2) != 0) {
			ep0_stall();
		}
	}
}

static void
ep0_finish(int p)
{
	ep0_status = p;
	ep0 = EP0_WAIT;
	ep0_try_status();
}

static void
ep0_effects(const struct acm_reply *r)
{
	if (r->effects & ACM_DO_ADDRESS) {
		set_reg(DCFG, DCFG_ADDRESS_MASK, (uint32_t)r->value << 3);
	}
	if (r->effects & ACM_DO_CONFIG) {
		bulk_down();
		if (r->value != 0) {
			bulk_up();
			hakios_say("usb: a computer has set the port up (%s speed)\n", acm.high_speed ? "high" : "full");
		}
	}
	if (r->effects & (ACM_DO_HALT | ACM_DO_CLEAR_HALT)) {
		int p = r->ep == ACM_EP_OUT ? BULK_OUT : r->ep == ACM_EP_IN ? BULK_IN : NOTIFY;

		if (r->effects & ACM_DO_HALT) {
			transfer_end(p);
			(void)command(p, CMD_STALL, 0, 0, NULL);
		} else {
			(void)command(p, CMD_CLEAR_STALL, 0, 0, NULL);
			bulk_listen();
		}
	}
}

static void
ep0_request(void)
{
	struct acm_reply r;
	uint8_t packet[8];

	for (uint32_t i = 0; i < sizeof(packet); i++) {
		packet[i] = dma[DMA_EP0 + i];
	}
	requests++;
	resets_unanswered = 0;
	acm_setup(&acm, packet, &r);
	ep0_effects(&r);
	ep0_had_data = r.action == ACM_IN || r.action == ACM_OUT;
	ep0_in = r.action == ACM_IN;
	switch (r.action) {
	case ACM_STATUS:
		ep0_finish(EP0_IN);
		break;
	case ACM_IN:
	case ACM_OUT:
		for (uint32_t i = 0; ep0_in && i < r.len; i++) {
			dma[DMA_EP0 + i] = r.data[i];
		}
		ep0_len = r.len;
		ep0 = EP0_DATA_STAGE;
		/* (what comes in is taken in whole packets) */
		if (transfer(ep0_in ? EP0_IN : EP0_OUT, DMA_EP0, ep0_in ? r.len : ACM_EP0_MPS, TRB_DATA) != 0) {
			ep0_stall();
		}
		break;
	default:
		ep0_stall();
		break;
	}
}

static void
ep0_done(int p)
{
	uint32_t size = ((volatile struct trb *)(dma + DMA_TRB(p)))->size;
	uint8_t data[ACM_EP0_MPS];
	uint32_t got;

	switch (ep0) {
	case EP0_REQUEST:
		ep0_request();
		break;
	case EP0_DATA_STAGE:
		if (TRB_SETUP_PENDING(size)) {
			ep0_listen();
			break;
		}
		if (!ep0_in) {
			got = MIN(ACM_EP0_MPS - MIN(size & TRB_SIZE_MASK, ACM_EP0_MPS), ep0_len);
			for (uint32_t i = 0; i < got; i++) {
				data[i] = dma[DMA_EP0 + i];
			}
			if (!acm_out_done(&acm, data, got)) {
				ep0_stall();
				break;
			}
		}
		ep0_finish(ep0_in ? EP0_OUT : EP0_IN);
		break;
	case EP0_STATUS_STAGE:
		ep0_listen();
		break;
	default:
		break;
	}
}

/* ---- what the controller says ---- */

static void
bus_reset(void)
{
	resets++;
	resets_unanswered++;
	hold_until = ms_from_now(HOLD_MS);
	bulk_down();
	(void)command(BULK_OUT, CMD_CLEAR_STALL, 0, 0, NULL);
	(void)command(BULK_IN, CMD_CLEAR_STALL, 0, 0, NULL);
	(void)command(NOTIFY, CMD_CLEAR_STALL, 0, 0, NULL);
	set_reg(DCFG, DCFG_ADDRESS_MASK, 0);
	acm_reset(&acm);
	typed_len = 0;
	if (ep0 != EP0_REQUEST) {
		transfer_end(EP0_OUT);
		transfer_end(EP0_IN);
		ep0_listen();
	}
}

static void
events(void)
{
	for (uint32_t count = reg(GEVNTCOUNT) & GEVNTCOUNT_MASK; count >= 4; count -= 4) {
		uint32_t event = *(volatile uint32_t *)(dma + DMA_EVENTS + event_at);
		int p = (int)(event >> 1 & 0x1f);

		event_at = (event_at + 4) % EVENTS_SIZE;
		if (!(event & 1)) {
			uint32_t kind = event >> 6 & 0xf;

			if (kind == EVENT_COMPLETE && p < ENDPOINTS) {
				endpoint[p].active = false;
				p <= EP0_IN ? ep0_done(p) : bulk_done(p);
			} else if (kind == EVENT_NOT_READY && p <= EP0_IN && (event >> 12 & 3) == 2) {
				ep0_asked = p;          /* (2: the status stage) */
				ep0_try_status();
			}
		} else if ((event >> 1 & 0x7f) == 0) {
			switch (event >> 8 & 0xf) {
			case EVENT_DISCONNECT:
				bulk_down();
				acm_reset(&acm);
				break;
			case EVENT_RESET:
				bus_reset();
				break;
			case EVENT_CONNECTED:
				acm.high_speed = (reg(DSTS) & DSTS_SPEED) == 0;
				(void)configure(EP0_OUT, 0, ACM_EP0_MPS, true);
				(void)configure(EP0_IN, 0, ACM_EP0_MPS, true);
				break;
			}
		}
		wr(regs + GEVNTCOUNT, 4);
	}
}

/* ---- up and down ---- */

/* The pull-up off, the controller halted, its events taken: it does not halt while some wait. */
static bool
halt(void)
{
	set_reg(DCTL, DCTL_RUN_STOP, 0);
	for (int ms = 0; ms < 100 && !(reg(DSTS) & DSTS_HALTED); ms++) {
		wr(regs + GEVNTCOUNT, reg(GEVNTCOUNT) & GEVNTCOUNT_MASK);
		delay(1000);
	}
	set_reg(GEVNTSIZ, 0, GEVNTSIZ_INTMASK);
	return (reg(DSTS) & DSTS_HALTED) != 0;
}

/* The controller reset and set up as a device, waiting for a request; the pull-up still off. */
static int
controller_up(void)
{
	uint32_t id = reg(GSNPSID);
	int us;

	if (id >> 16 != 0x5533 && id >> 16 != 0x3331) {
		hakios_say("usb: 3: no DWC3 there (GSNPSID %08x)\n", id);
		return ENODEV;
	}
	wr(regs + DCTL, DCTL_CSFTRST);
	for (us = 0; us < 500000 && (reg(DCTL) & DCTL_CSFTRST); us += 10) {
		delay(10);
	}
	if (reg(DCTL) & DCTL_CSFTRST) {
		hakios_say("usb: 3: the controller's reset does not end: the PHY gives it no clock?\n");
		return ETIMEDOUT;
	}
	set_reg(GUSB2PHYCFG, GUSB2_U2_FREECLK | GUSB2_ENBLSLPM | GUSB2_SUSPHY | phy->gusb2_clear, phy->gusb2_set);
	set_reg(GUSB3PIPECTL, 0, phy->gusb3_set);
	if (phy->gfladj_clear != 0) {
		set_reg(GFLADJ, phy->gfladj_clear, phy->gfladj_set);
	}
	set_reg(GCTL, GCTL_SCALEDOWN_MASK | GCTL_PRTCAPDIR_MASK, GCTL_DEVICE | GCTL_SOFITPSYNC);
	set_reg(GSBUSCFG0, 0, GSBUSCFG0_BURSTS);
	set_reg(GSBUSCFG1, 0, GSBUSCFG1_PIPELINE);

	for (uint32_t i = 0; i < DMA_EP0; i += 4) {
		*(volatile uint32_t *)(dma + i) = 0;    /* the events and the TRBs */
	}
	memset(endpoint, 0, sizeof(endpoint));
	event_at = 0;
	wr(regs + GEVNTADRLO, (uint32_t)(dma_pa + DMA_EVENTS));
	wr(regs + GEVNTADRHI, (uint32_t)((dma_pa + DMA_EVENTS) >> 32));
	wr(regs + GEVNTSIZ, EVENTS_SIZE);
	wr(regs + GEVNTCOUNT, 0);
	set_reg(DCFG, DCFG_SPEED_MASK | DCFG_ADDRESS_MASK | DCFG_LPM_CAP, 0);
	wr(regs + DEVTEN, DEVTEN_OURS);

	if (command(0, CMD_START_CONFIG, 0, 0, NULL) != 0) {
		return EIO;
	}
	for (int p = 0; p < ENDPOINTS; p++) {
		if (command(p, CMD_RESOURCE, 1, 0, NULL) != 0) {
			return EIO;
		}
	}
	if (configure(EP0_OUT, 0, ACM_EP0_MPS, false) != 0 || configure(EP0_IN, 0, ACM_EP0_MPS, false) != 0) {
		return EIO;
	}
	wr(regs + DALEPENA, 1u << EP0_OUT | 1u << EP0_IN);
	acm_reset(&acm);
	ep0_listen();
	return ep0 == EP0_REQUEST ? 0 : EIO;
}

static int
pull_up(void)
{
	set_reg(DCTL, DCTL_KEEP_CONNECT | DCTL_U1U2_MASK, DCTL_RUN_STOP);
	for (int ms = 0; ms < 100; ms++) {
		if (!(reg(DSTS) & DSTS_HALTED)) {
			running = true;
			return 0;
		}
		delay(1000);
	}
	hakios_say("usb: 4: the controller does not start (DSTS %08x)\n", reg(DSTS));
	return ETIMEDOUT;
}

/* A host that resets the bus and gets no answer: everything again, as after a replug; at most every five seconds. */
static void
start_again(void)
{
	hakios_say("usb: %u bus resets and no request: the link starts again\n", resets_unanswered);
	resets_unanswered = 0;
	restart_at = ms_from_now(5000);
	for (int p = 0; p < ENDPOINTS; p++) {
		transfer_end(p);
	}
	(void)halt();
	if (phy->on() != 0 || controller_up() != 0 || pull_up() != 0) {
		resets_unanswered = SILENT_RESETS;      /* (tried again then) */
	}
}

static int
start(void)
{
	vm_offset_t memory = 0;
	int error;

	regs = ml_io_map((vm_offset_t)phy->dwc3, 0x10000);
	hakios_say("usb: usb_gadget=%u on %s: 1 look, 2 the PHY, 3 the controller, 4 a computer sees it, 5 the log\n", steps, phy->soc);
	if (steps < 2) {
		return 0;
	}
	error = phy->on();
	if (error != 0) {
		hakios_say("usb: 2: the PHY does not come up (%d)\n", error);
		return error;
	}
	hakios_say("usb: 2: the PHY is up; controller %08x, DCTL %08x, DSTS %08x\n", reg(GSNPSID), reg(DCTL), reg(DSTS));
	if (steps < 3) {
		return 0;
	}
	if (reg(DCTL) & DCTL_RUN_STOP) {
		hakios_say("usb: 3: the firmware left it running: %s\n", halt() ? "halted" : "it does not halt; going on");
	}
	if (kmem_alloc_contig(kernel_map, &memory, DMA_SIZE, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	FlushPoC_DcacheRegion(memory, DMA_SIZE);
	dma_pa = kvtophys(memory);
	dma = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)dma_pa, DMA_SIZE, VM_WIMG_WCOMB);
	error = controller_up();
	if (error != 0) {
		return error;
	}
	hakios_say("usb: 3: the controller is set up\n");
	if (steps >= 5) {
		ring = kalloc_data(RING_SIZE, Z_WAITOK);
		if (ring == NULL) {
			return ENOMEM;
		}
		loader_log_tap_set(tap);
	}
	return steps < 4 ? 0 : pull_up();
}

/* One round of the poll; how long to wait for the next. */
static uint32_t
poll(void)
{
	static uint64_t moved_at, moved;

	if (resets_unanswered >= SILENT_RESETS && mach_absolute_time() >= restart_at) {
		start_again();
	}
	events();
	send_log();
	if (acm.lines & 1) {
		last_open = mach_absolute_time();
	} else if (recovery_after != 0 && ms_since(last_open) >= recovery_after * 1000ull) {
		last_open = mach_absolute_time();       /* (should it not work, not again at once) */
		to_recovery("nobody has the port open (recovery_after=)");
	}
	if (moved != sent + requests + resets || endpoint[BULK_IN].active) {
		moved = sent + requests + resets;
		moved_at = mach_absolute_time();
	}
	return ms_since(moved_at) < 200 ? 1 : 10;
}

static void
usb_thread(__unused void *argument, __unused wait_result_t result)
{
	int error = start();

	if (error != 0) {
		hakios_say("usb: not up (%d)\n", error);
	}
	last_open = mach_absolute_time();
	/* (recovery_after= holds for a link that never came up as well: nobody can have that one open) */
	while (!stopped && (running || recovery_after != 0)) {
		uint32_t wait = 1000;

		if (!running) {
			if (ms_since(last_open) >= recovery_after * 1000ull) {
				last_open = mach_absolute_time();
				to_recovery("the USB link is not up (recovery_after=)");
			}
		} else if (os_atomic_cmpxchg(&busy, 0, 1, acquire)) {
			wait = poll();
			os_atomic_store(&busy, 0, release);
			if (want_return) {
				loader_return();
			}
		}
		IOSleep(wait);
	}
	(void)thread_terminate(current_thread());
}

/* On the way back to the loader: the other processors stopped, interrupts off. */
void
hakios_usb_quiesce(void)
{
	if (dma == NULL || stopped) {
		return;
	}
	stopped = true;
	for (int i = 0; i < 1000 && !os_atomic_cmpxchg(&busy, 0, 1, acquire); i++) {
		delay(100);             /* (the poll is in the middle of it; after 100 ms it is gone with its processor) */
	}
	for (int ms = 0; ms < DRAIN_MS && running && (acm.lines & 1) && (endpoint[BULK_IN].active || ring_in != ring_out); ms++) {
		events();
		send_log();
		delay(1000);
	}
	loader_log_tap_set(NULL);
	for (int p = 0; p < ENDPOINTS; p++) {
		transfer_end(p);
	}
	(void)halt();
	phy->off();
}

static bool
phy_found(void)
{
	static const struct dwc3_phy *const phys[] = { &hakios_exynos990_usb };
	const struct hakios_board *board = hakios_board();

	for (unsigned i = 0; board != NULL && i < sizeof(phys) / sizeof(phys[0]); i++) {
		if (strcmp(board->soc, phys[i]->soc) == 0) {
			phy = phys[i];
		}
	}
	return phy != NULL;
}

/* ---- the port the other way round: a host, for what is plugged into the phone (usb_headphones.c) ---- */

vm_offset_t
hakios_dwc3_host(void)
{
	uint32_t id;
	int us;

	if (steps != 0 || !phy_found() || phy->host == NULL) {
		return 0;               /* (usb_gadget: it is a device's) */
	}
	if (regs == 0) {
		regs = ml_io_map((vm_offset_t)phy->dwc3, 0x10000);
	}
	if (phy->host() != 0) {
		return 0;
	}
	id = reg(GSNPSID);
	if (id >> 16 != 0x5533 && id >> 16 != 0x3331) {
		hakios_say("usb: no DWC3 there (GSNPSID %08x)\n", id);
		return 0;
	}
	/* (its reset is a register of the device's side: a host's own, which comes after, leaves the settings below alone) */
	set_reg(GCTL, GCTL_PRTCAPDIR_MASK, GCTL_DEVICE);
	wr(regs + DCTL, DCTL_CSFTRST);
	for (us = 0; us < 500000 && (reg(DCTL) & DCTL_CSFTRST); us += 10) {
		delay(10);
	}
	if (reg(DCTL) & DCTL_CSFTRST) {
		hakios_say("usb: the controller's reset does not end: the PHY gives it no clock?\n");
		return 0;
	}
	delay_for_interval(50, NSEC_PER_MSEC);
	set_reg(GUSB2PHYCFG, GUSB2_U2_FREECLK | GUSB2_ENBLSLPM | GUSB2_SUSPHY | phy->gusb2_clear, phy->gusb2_set);
	set_reg(GUSB3PIPECTL, 0, phy->gusb3_set);
	if (phy->gfladj_clear != 0) {
		set_reg(GFLADJ, phy->gfladj_clear, phy->gfladj_set);
	}
	set_reg(GUCTL, phy->guctl_clear, phy->guctl_set);
	set_reg(GCTL, GCTL_SCALEDOWN_MASK | GCTL_PRTCAPDIR_MASK | GCTL_SOFITPSYNC, GCTL_HOST);
	set_reg(GSBUSCFG0, 0, GSBUSCFG0_BURSTS);
	set_reg(GSBUSCFG1, 0, GSBUSCFG1_PIPELINE);
	hakios_say("usb: the controller (%08x) is a host\n", id);
	return regs;
}

void
hakios_dwc3_host_end(void)
{
	if (steps == 0 && phy != NULL) {
		phy->off();
	}
}

void
hakios_usb_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("usb_gadget", &steps, sizeof(steps)) || steps == 0) {
		return;
	}
	if (!phy_found()) {
		hakios_say("usb: usb_gadget=%u, but this kernel does not know this SoC's USB PHY\n", steps);
		return;
	}
	if (PE_parse_boot_argn("recovery_after", &recovery_after, sizeof(recovery_after)) && recovery_after != 0) {
		recovery_after = MAX(recovery_after, 30);
	}
	if (kernel_thread_start(usb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "hakios usb");
		thread_deallocate(thread);
	}
}
