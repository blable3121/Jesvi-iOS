/*
 * The USB port's driver (drivers/board/dwc3.c, usb_acm.h) against a model of the controller -- its registers, the
 * transfers it is given, the events it says things with -- and a computer played by the test: the port plugged in and set
 * up as Linux does it, the kernel's log read from its first line, commands typed, the port left alone.
 *
 *   dwc3_driver_test SCENARIO
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#include "board/dwc3.c"

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the kernel's and the phone's part ---- */

#define BASE    0x10e00000ul
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int f __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }
static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }

static unsigned phy_ons, phy_offs, recoveries, returns;
static int phy_error;
static int phy_on(void) { phy_ons++; return phy_error; }
static void phy_off(void) { phy_offs++; }
static void recovery(void) { recoveries++; }
void loader_return(void) { returns++; }
const struct dwc3_phy hakios_exynos990_usb = { .soc = "exynos990", .dwc3 = BASE, .on = phy_on, .off = phy_off, .recovery = recovery };

static void (*tapped)(char c);
static void
said(const char *text)
{
	for (; *text != 0 && tapped != NULL; text++) {
		tapped(*text);
	}
}
void
loader_log_tap_set(void (*tap)(char c))
{
	tapped = tap;
	said("the first line\n");
}

/* ---- the controller ---- */

static uint32_t registers[0x10000 / 4];
static bool given[ENDPOINTS];           /* a transfer is the controller's */
static unsigned stalls;
static uint32_t events_put;             /* where its next event goes */
#define REG(r) registers[(r) / 4]

uint32_t
hakios_test_rd(vm_offset_t address)
{
	return registers[(address - BASE) / 4];
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t offset = (uint32_t)(address - BASE);

	switch (offset) {
	case GEVNTCOUNT:
		REG(offset) -= MIN(value & GEVNTCOUNT_MASK, REG(offset));
		return;
	case DCTL:
		if (value & DCTL_CSFTRST) {     /* a reset: it forgets its events and its transfers */
			REG(GEVNTCOUNT) = 0;
			events_put = 0;
			memset(given, 0, sizeof(given));
		}
		REG(DCTL) = value & ~DCTL_CSFTRST;
		REG(DSTS) = (value & DCTL_RUN_STOP) ? REG(DSTS) & ~DSTS_HALTED : REG(DSTS) | DSTS_HALTED;
		return;
	}
	REG(offset) = value;
	if (offset >= DEP(0) && offset < DEP(ENDPOINTS) && (offset & 0xf) == DEPCMD) {
		int p = (int)(offset - DEP(0)) / 16;

		REG(offset) = 0;
		switch (value & 0xf) {
		case CMD_START: {
			volatile struct trb *t = (volatile struct trb *)(uintptr_t)((uint64_t)REG(DEP(p) + DEPCMDPAR0) << 32 | REG(DEP(p) + DEPCMDPAR1));

			CHECK(!given[p] && (t->control & TRB_OWNED) && (REG(DALEPENA) & 1u << p), "endpoint %d: a transfer it can take", p);
			given[p] = true;
			REG(offset) = 5u << 16;
			break;
		}
		case CMD_END:
			CHECK((value >> 16 & 0x7f) == 5, "the transfer it was told of");
			given[p] = false;
			break;
		case CMD_STALL:
			stalls++;
			given[p] = false;
			break;
		}
	}
}

static void
event(uint32_t e)
{
	*(volatile uint32_t *)(dma + DMA_EVENTS + events_put) = e;
	events_put = (events_put + 4) % EVENTS_SIZE;
	REG(GEVNTCOUNT) += 4;
	(void)poll();
}

static volatile struct trb *trb(int p) { return (volatile struct trb *)(dma + DMA_TRB(p)); }

/* the transfer on an endpoint done, LEFT bytes of it not moved */
static void
done(int p, uint32_t left)
{
	CHECK(given[p], "endpoint %d has a transfer", p);
	given[p] = false;
	trb(p)->size = left;
	trb(p)->control &= ~TRB_OWNED;
	event(EVENT_COMPLETE << 6 | (uint32_t)p << 1);
}

/* ---- the computer ---- */

static uint8_t answer[256];

/* one request; the length of the answer, or -1: refused */
static int
ask(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len, const void *data)
{
	const uint8_t packet[8] = { type, request, (uint8_t)value, value >> 8, (uint8_t)index, index >> 8, (uint8_t)len, len >> 8 };
	unsigned before = stalls;
	int got = 0, status = EP0_IN;

	memcpy((void *)(uintptr_t)(dma + DMA_EP0), packet, 8);
	done(EP0_OUT, 0);
	if (stalls != before) {
		return -1;
	}
	if (len != 0 && (type & 0x80)) {
		got = (int)(trb(EP0_IN)->size & TRB_SIZE_MASK);
		CHECK(got <= len && given[EP0_IN], "an answer of %d for %u", got, len);
		memcpy(answer, (void *)(uintptr_t)(dma + DMA_EP0), (size_t)got);
		done(EP0_IN, 0);
		status = EP0_OUT;
	} else if (len != 0) {
		memcpy((void *)(uintptr_t)(dma + DMA_EP0), data, len);
		done(EP0_OUT, ACM_EP0_MPS - len);
	}
	CHECK(!given[status], "no status stage before it is asked for");
	event(2u << 12 | EVENT_NOT_READY << 6 | (uint32_t)status << 1);
	CHECK((trb(status)->control >> 4 & 0x3f) == (len != 0 ? 4 : 3), "the status stage's kind: %x", trb(status)->control);
	done(status, 0);
	return got;
}

static void
plugged_in(void)
{
	event(EVENT_RESET << 8 | 1);
	event(EVENT_CONNECTED << 8 | 1);
}

/* as Linux: the device, the address, the configuration, the strings, set up, the port's settings */
static void
set_up(void)
{
	static const uint8_t b115200[7] = { 0x00, 0xc2, 0x01, 0, 0, 0, 8 };

	CHECK(ask(0x80, 6, 0x100, 0, 64, NULL) == 18 && answer[0] == 18 && answer[4] == 2, "the device");
	CHECK(ask(0x00, 9, 1, 0, 0, NULL) == -1, "not set up without an address");
	CHECK(ask(0x00, 5, 9, 0, 0, NULL) == 0 && (REG(DCFG) >> 3 & 0x7f) == 9, "the address");
	CHECK(ask(0x80, 6, 0x200, 0, 9, NULL) == 9 && answer[2] == 67, "the configuration's head: %u", answer[2]);
	CHECK(ask(0x80, 6, 0x200, 0, 255, NULL) == 67, "the configuration");
	for (int at = 0, ends = 0; at < 67; at += answer[at]) {
		CHECK(answer[at] >= 4, "a descriptor's length at %d", at);
		if (answer[at] < 4) {
			break;
		}
		ends += answer[at + 1] == 5;
		CHECK(at + answer[at] < 67 || ends == 3, "three endpoints: %d", ends);
	}
	CHECK(ask(0x80, 6, 0x302, 0x409, 255, NULL) > 10 && answer[1] == 3 && answer[2] == 'H', "its name");
	CHECK(ask(0x80, 6, 0xf00, 0, 5, NULL) == -1, "no BOS");
	CHECK(ask(0x00, 9, 1, 0, 0, NULL) == 0 && (REG(DALEPENA) & BULK_MASK) == BULK_MASK, "set up");
	CHECK(ask(0x21, 0x20, 0, 0, 7, b115200) == 0, "the line's coding");
	CHECK(ask(0xa1, 0x21, 0, 0, 7, NULL) == 7 && memcmp(answer, b115200, 7) == 0, "the same back");
}

static void
open_port(void)
{
	CHECK(ask(0x21, 0x22, 3, 0, 0, NULL) == 0, "a program opens the port");
	(void)poll();
}

static char read_text[8192];
static uint32_t read_len;
static void
read_log(void)
{
	while (given[BULK_IN]) {
		uint32_t n = trb(BULK_IN)->size & TRB_SIZE_MASK;

		CHECK(read_len + n < sizeof(read_text), "too much");
		memcpy(read_text + read_len, (void *)(uintptr_t)(dma + DMA_IN), n);
		read_len += n;
		done(BULK_IN, 0);
	}
}

static void
type(const char *text)
{
	uint32_t n = (uint32_t)strlen(text);

	memcpy((void *)(uintptr_t)(dma + DMA_OUT), text, n);
	done(BULK_OUT, 512 - n);
}

static void
up(void)
{
	REG(GSNPSID) = 0x5533300a;
	REG(DSTS) = DSTS_HALTED;
	steps = 5;
	phy = &hakios_exynos990_usb;
	CHECK(start() == 0 && running, "up: %s", log_text);
	last_open = mach_absolute_time();
}

/* ---- scenarios ---- */

static void
the_log(void)
{
	up();
	plugged_in();
	CHECK(acm.high_speed, "high speed");
	set_up();
	CHECK(!given[BULK_IN], "nothing is sent before a program listens");
	open_port();
	read_log();
	said("a later line\n");
	(void)poll();
	read_log();
	CHECK(strstr(read_text, "the first line\r\n") == read_text, "from its first line: %s", read_text);
	CHECK(strstr(read_text, "a later line\r\n") != NULL, "and on: %s", read_text);
}

static void
commands(void)
{
	up();
	plugged_in();
	set_up();
	open_port();
	type("us");
	type("x\bb\r\n");
	CHECK(strstr(log_text, "usb: high speed, 1 resets") != NULL, "%s", log_text);
	type("return\n");
	CHECK(want_return && recoveries == 0, "return");
	type("recovery\n");
	CHECK(recoveries == 1, "recovery");
	type("nonsense\n");
	CHECK(strstr(log_text, "help, usb (the link)") != NULL, "%s", log_text);
}

/* the computer restarts, or the cable is put in again: all of it once more, in the middle of a request too */
static void
again(void)
{
	up();
	plugged_in();
	set_up();
	open_port();
	plugged_in();
	CHECK(acm.config == 0 && !given[BULK_IN] && !given[BULK_OUT] && (REG(DCFG) >> 3 & 0x7f) == 0, "as just plugged in");
	set_up();
	open_port();
	read_log();
	CHECK(strstr(read_text, "the first line") != NULL || sent == 0, "the log goes on");
	CHECK(phy_ons == 1, "no need to start again");
}

/* resets and no request: the link is started again, and works */
static void
no_answer(void)
{
	up();
	for (int i = 0; i < SILENT_RESETS; i++) {
		plugged_in();
	}
	(void)poll();
	CHECK(phy_ons == 2 && (REG(DCTL) & DCTL_RUN_STOP), "started again: %u", phy_ons);
	plugged_in();
	set_up();
}

/* nobody has the port open: into recovery after a while, and not while one has */
static void
nobody_home(void)
{
	uint64_t minute;

	nanoseconds_to_absolutetime(61 * NSEC_PER_SEC, &minute);
	up();
	recovery_after = 60;
	(void)poll();
	CHECK(recoveries == 0, "not at once");
	plugged_in();
	set_up();
	open_port();
	last_open -= minute;
	(void)poll();
	CHECK(recoveries == 0, "not while the port is open");
	CHECK(ask(0x21, 0x22, 0, 0, 0, NULL) == 0, "closed");
	last_open -= minute;
	(void)poll();
	CHECK(recoveries == 1, "a minute after it was closed");
}

static void
the_way_back(void)
{
	up();
	plugged_in();
	set_up();
	open_port();
	read_log();
	stopped = false;
	acm.lines = 0;                  /* (nobody takes the rest: it is not waited for) */
	hakios_usb_quiesce();
	CHECK(!(REG(DCTL) & DCTL_RUN_STOP) && phy_offs == 1 && tapped == NULL, "stopped");
	for (int p = 0; p < ENDPOINTS; p++) {
		CHECK(!given[p], "nothing of endpoint %d's is the controller's any more", p);
	}
	hakios_usb_quiesce();
	CHECK(phy_offs == 1, "once");
}

static void
no_phy(void)
{
	phy_error = ENXIO;
	steps = 5;
	phy = &hakios_exynos990_usb;
	CHECK(start() == ENXIO && !running && dma == NULL, "not up");
	hakios_usb_quiesce();
	CHECK(phy_offs == 0, "nothing to put away");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "the_log", the_log }, { "commands", commands }, { "again", again }, { "no_answer", no_answer },
		{ "nobody_home", nobody_home }, { "the_way_back", the_way_back }, { "no_phy", no_phy },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
