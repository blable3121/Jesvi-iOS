/*
 * The Exynos 990's display controller as the display driver uses it (drivers/board/exynos_dpp.c), over made-up registers
 * set as S-Boot leaves them: the window found and fed from the channel with the scaler, a picture's size and address, the
 * light, the way back to the firmware's own, frames above 4 GB seen through the memory unit, and a controller that is not
 * set that way left alone. And the panel at 120 (exynos_panel.h), with a panel behind the link that does what it is told,
 * refreshes as it is set to, and has its voltages in a flash chip: what it was sent is what Samsung's kernel sends it.
 */
#include <stdarg.h>
#include <time.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#define __builtin_arm_dsb(kind)                 ((void)(kind))
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }
#define ROOM_PHYS       0x8c0001000ull          /* (as on the phone: a page's alignment, not the table's) */
#define TABLE_PHYS      0x8c0004000ull
static uint64_t clock_now = 1000000000;
static uint64_t the_time(void);
static void the_time_goes(uint64_t nanoseconds);
#define mach_absolute_time()    the_time()
#define delay_for_interval(interval, scale)     the_time_goes((uint64_t)(interval) * (scale))
static vm_offset_t room_at(void);
uint64_t kvtophys(vm_offset_t va) { return ROOM_PHYS + (va - room_at()); }
static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#include "board/exynos_dpp.c"
static vm_offset_t room_at(void) { return (vm_offset_t)room; }

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#define FIRST   0x19041000ull
static uint32_t regs[0xc8000 / 4];
static unsigned writes;
static uint32_t *reg(vm_offset_t a) { return &regs[(a - FIRST) / 4]; }

/*
 * The panel. It takes packets as the link sends them, keeps its registers by what is written where, and refreshes: each
 * time the controller, unless its trigger is shut, takes what it was asked to take and says that a frame begins.
 */
static struct {
	uint8_t reg[256][128];
	uint8_t pps[128], payload[256], id[3];
	unsigned offset, held, asked, answers, packets;
	uint32_t answer[4];
	bool open, dsc, deaf, lazy;                     /* (deaf: packets do not leave; lazy: at 60 whatever it is told) */
	unsigned torn;                                  /* frames of a size that is not the panel's */
	uint64_t refreshed;
} panel;
static void (*handler[2])(void *, uint32_t);

static bool at_120(void) { return panel.reg[0x60][0] == 0x08 && !panel.lazy; }

static void
panel_takes(uint8_t kind, uint32_t length)
{
	const uint8_t *b = panel.payload;

	panel.packets++;
	panel.held = 0;
	if (kind == DSI_PPS) {
		CHECK(length == 128);
		memcpy(panel.pps, b, 128);
		return;
	}
	CHECK(kind == DSI_LONG && length > 0);
	if (b[0] == 0x9f || b[0] == 0xf0) {
		panel.open = b[1] == (b[0] == 0x9f ? 0xa5 : 0x5a);
		return;
	}
	CHECK(panel.open);
	if (b[0] == 0xb0) {
		panel.offset = b[1];
		return;
	}
	memcpy(panel.reg[b[0]] + panel.offset, b + 1, length - 1);
	panel.offset = 0;
}

/* does the time go on: a refresh, if one is due */
static void
panel_lives(void)
{
	uint64_t period;

	nanoseconds_to_absolutetime(at_120() ? 8333333 : 16666667, &period);
	if (panel.reg[0x60][0] == 0xff || clock_now - panel.refreshed < period) {
		return;
	}
	panel.refreshed = clock_now;
	if ((*reg(DECON + TRIGGER) & TRIGGER_SHUT) != 0) {
		return;
	}
	*reg(DECON + UPDATE_REQ) = 0;
	{
		const uint32_t w = (uint32_t)(panel.reg[0x2a][2] << 8 | panel.reg[0x2a][3]) + 1;
		const uint32_t h = (uint32_t)(panel.reg[0x2b][2] << 8 | panel.reg[0x2b][3]) + 1;

		if (w > 1 && (*reg(DECON + 0xa0) != (h << 16 | w) || *reg(LINK + L_LINES) != h || *reg(DECON + WIN_END(5)) != ((h - 1) << 16 | (w - 1)))) {
			panel.torn++;
		}
	}
	if (handler[1] != NULL && (*reg(DECON + INT_ENABLE) & INT_FRAME_BEGUN) != 0) {
		*reg(DECON + INT_PENDING) |= INT_FRAME_BEGUN;
		handler[1](NULL, 286);
		clock_now += period / 2;
		*reg(DECON + INT_PENDING) |= INT_FRAME_DONE;
		handler[0](NULL, 285);
	}
}
static bool passing;                                    /* the time goes by itself, a little at every look */
static uint64_t
the_time(void)
{
	static bool in;

	if (passing && !in) {
		in = true;
		clock_now += 20000;
		panel_lives();
		in = false;
	}
	return clock_now;
}

static void
the_time_goes(uint64_t nanoseconds)
{
	uint64_t ticks;

	nanoseconds_to_absolutetime(nanoseconds, &ticks);
	for (const uint64_t end = clock_now + ticks; passing && clock_now < end;) {
		(void)the_time();
	}
}

/* The flash chip, on its bus: a FIFO that echoes, but where the chip answers. */
static struct { uint8_t cell[VOLTAGES_SIZE], in[128]; unsigned got, put, taken, at; uint32_t address, config; bool chosen; } flash;
static uint32_t others[4][0x1000 / 4];                  /* pins, clocks, the USI's mode, the bus */
static uint32_t *
other(vm_offset_t a)
{
	switch (a & ~0xfffull) {
	case 0x15c30000: return &others[0][(a & 0xfff) / 4];
	case 0x15c01000: case 0x15c02000: case 0x15c03000: return &others[1][(a - 0x15c01000) % 0x1000 / 4];
	case 0x15c22000: return &others[2][(a & 0xfff) / 4];
	case 0x15d20000: return &others[3][(a & 0xfff) / 4];
	default: fprintf(stderr, "no such register: %llx\n", (unsigned long long)a); abort();
	}
}

uint32_t
hakios_test_rd(vm_offset_t a)
{
	if (a < FIRST || a >= FIRST + sizeof(regs)) {
		if (a == 0x15d20000 + SPI_STATUS) {
			return (flash.config & SPI_RECEIVE) != 0 ? (flash.put - flash.taken) << 15 : 0;
		}
		if (a == 0x15d20000 + SPI_RX) {
			return flash.in[flash.taken++ % sizeof(flash.in)];
		}
		return *other(a);
	}
	if (a == DECON + GLOBAL_CONTROL) {
		(void)the_time();
		return *reg(a) | ((*reg(DECON + TRIGGER) & TRIGGER_SHUT) != 0 ? IDLE : 0);
	}
	if (a == LINK + L_QUEUES) {
		return (panel.deaf ? 0 : L_ALL_SENT) | (panel.answers == 0 ? L_NO_ANSWER : 0);
	}
	if (a == LINK + L_ANSWER) {
		CHECK(panel.answers != 0);
		return panel.answer[2 - panel.answers--];
	}
	return *reg(a);
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	writes++;
	if (a < FIRST || a >= FIRST + sizeof(regs)) {
		*other(a) = v;
		if (a == 0x15d20000 + SPI_SELECT) {
			flash.chosen = v == 0;
			flash.at = flash.address = 0;
		} else if (a == 0x15d20000 + SPI_CONFIG) {
			flash.config = v;
			if ((v & SPI_RESET) != 0) {
				flash.put = flash.taken = 0;
			}
		} else if (a == 0x15d20000 + SPI_TX) {
			CHECK(flash.chosen && (flash.at != 0 || v == FLASH_READ));      /* (reading is all that is ever asked of it) */
			if (flash.at > 0 && flash.at < 4) {
				flash.address = flash.address << 8 | v;
			}
			flash.in[flash.put++ % sizeof(flash.in)] = flash.at < 4 ? 0xff :
			    flash.address == VOLTAGES_AT && flash.at - 4 < sizeof(flash.cell) ? flash.cell[flash.at - 4] : 0xff;
			flash.at++;
		}
		return;
	}
	if (a == LINK + L_PAYLOAD) {
		CHECK(panel.held + 4 <= sizeof(panel.payload));
		memcpy(panel.payload + panel.held, &v, 4);
		panel.held += 4;
		return;
	}
	if (a == LINK + L_HEADER) {
		CHECK((*reg(DECON + TRIGGER) & TRIGGER_SHUT) != 0);             /* (never into a frame) */
		if ((v & 0xff) == DSI_ANSWER_SIZE) {
			panel.asked = v >> 8 & 0xffff;
		} else if ((v & 0xff) == DSI_READ) {
			CHECK((v & L_ANSWER_WANTED) != 0 && ((v >> 8 & 0xff) == 0x04 || (v >> 8 & 0xff) == 0x52));
			panel.answer[0] = 0x1c | panel.asked << 8;
			panel.answer[1] = panel.id[0] | (uint32_t)panel.id[1] << 8 | (uint32_t)panel.id[2] << 16;
			panel.answers = 2;
			if ((v >> 8 & 0xff) == 0x52) {          /* (two bytes come in the packet's head) */
				CHECK(panel.asked == 2);
				panel.answer[1] = 0x22 | (uint32_t)panel.reg[0x51][0] << 8 | (uint32_t)panel.reg[0x51][1] << 16;
				panel.answers = 1;
			}
			*reg(LINK + L_HAPPENED) |= L_ANSWERED;
		} else if ((v & 0xff) == DSI_COMPRESS) {
			panel.dsc = (v >> 8 & 0xff) == 1;
		} else {
			panel_takes(v & 0xff, v >> 8 & 0xffff);
		}
		return;
	}
	if (a == LINK + L_HAPPENED) {
		*reg(a) &= ~v;
		return;
	}
	if (a == DECON + INT_PENDING) {
		*reg(a) &= ~v;
		return;
	}
	if (a == FETCH(SCALER) + F_IRQ) {               /* (what happened goes away by being written) */
		*reg(a) = (*reg(a) & ~(v & F_IRQ_SEEN) & F_IRQ_SEEN) | (v & ~F_IRQ_SEEN);
		return;
	}
	*reg(a) = v;
}

#define FB      0xf1000000u
static void
sboot(void)
{
	*reg(DECON + DATA_PATH_0) = 1u << 20;           /* window 5, from channel 0 */
	*reg(DECON + DATA_PATH_1) = 0x00543210u & ~(7u << 20);
	*reg(DECON + WIN_CONTROL_0(5)) = 0xffu << 16 | 1u << 8 | 2;
	*reg(FETCH(0) + F_IN_CON) = 0xffu << 24 | 0x40u << 16 | 3u << 8;
	*reg(FETCH(0) + F_IMG_SIZE) = 3088u << 16 | 1440;
	*reg(FETCH(0) + F_BASE) = FB;
	*reg(SCALE(5) + S_IN_CON) = 0xf9;
	*reg(DECON + TRIGGER) = 0x1001;
	*reg(DECON + WIN_END(5)) = 3087u << 16 | 1439;
	/* (the encoders' and the link's, as Samsung's kernel printed them on the phone at 1440x3088) */
	{
		static const struct { uint32_t at, value; } said[] = {
			{ 0x0a0, 0x0c1005a0 }, { 0x120, 0x0c1000f0 }, { 0x124, 0xf0 }, { 0x128, 0x00c100f0 }, { 0x200, 0x0c1005a0 },
			{ 0x0c, 0x30f0 }, { 0x20, 0x11000089 }, { 0x24, 0x30800c10 }, { 0x28, 0x02d000c1 }, { 0x2c, 0x02d002d0 },
			{ 0x30, 0x020001b4 }, { 0x34, 0x0020158b }, { 0x38, 0x000a000c }, { 0x3c, 0x00800066 }, { 0x40, 0x180010f0 },
		};
		static const struct { uint32_t at, value; } link[] = {
			{ 0x30, 0xc10 }, { 0x34, 0x14cc }, { 0x38, 0x1e0 }, { 0x3c, 0x0c1001e0 }, { 0x78, 0x02d002d0 }, { 0x84, 0x1c },
			{ 0x88, 0x2d3a345e },
		};

		for (unsigned i = 0; i < 15; i++) {
			*reg(DECON + (i < 5 ? 0 : 0x4000) + said[i].at) = said[i].value;
			*reg(DECON + (i < 5 ? 0 : 0x5000) + said[i].at) = said[i].value;
		}
		for (unsigned i = 0; i < 7; i++) {
			*reg(LINK + link[i].at) = link[i].value;
		}
	}
	memcpy(panel.id, "\x81\x04\x56", 3);
	for (unsigned row = 0; row < 6; row++) {                        /* (made up, each row its own) */
		for (unsigned i = 0; i < 14; i++) {
			flash.cell[14 * row + i] = (uint8_t)(0x30 + 16 * row + i);
		}
	}
	for (unsigned i = 0, sum = 5 + 3; i < 84; i++) {
		sum += flash.cell[i];
		flash.cell[84] = (uint8_t)(sum >> 8);
		flash.cell[85] = (uint8_t)sum;
	}
	memcpy(flash.cell + 86, "\x01\x05\x03", 3);
}

static void
the_frame_is_scaled(void)
{
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	CHECK(*reg(DECON + DATA_PATH_1) == (0x00543210u & ~(7u << 20)));        /* (nothing on the panel changes yet) */
	CHECK(*reg(FETCH(5) + F_IN_CON) == (0xffu << 24 | 0x40u << 16 | 7u << 8));
	CHECK(*reg(SCALE(5) + S_IN_CON) == 0xf0);
	hakios_exynos_scan_show(0xc0004000u, 828, 1792, 3328, 255);
	CHECK(*reg(FETCH(5) + F_BASE) == 0xc0004000u);
	CHECK(*reg(FETCH(5) + F_SRC_SIZE) == (1792u << 16 | 832));
	CHECK(*reg(FETCH(5) + F_IMG_SIZE) == (1792u << 16 | 828));
	CHECK(*reg(SCALE(5) + S_IMG_SIZE) == (1792u << 16 | 828));
	CHECK(*reg(SCALE(5) + S_SCALED_SIZE) == (3088u << 16 | 1440));
	CHECK(*reg(SCALE(5) + S_H_RATIO) == 602931);
	CHECK(*reg(SCALE(5) + S_V_RATIO) == 608500);
	CHECK(*reg(DECON + DATA_PATH_1) == ((0x00543210u & ~(7u << 20)) | 5u << 20));
	CHECK(*reg(DECON + WIN_CONTROL_0(5)) == (0xffu << 16 | 1u << 8 | 2));
	CHECK(*reg(DECON + UPDATE_REQ) == (1u << 31 | 1u << 5) && !hakios_exynos_scan_taken());
	*reg(DECON + UPDATE_REQ) = 0;
	CHECK(hakios_exynos_scan_taken());
	/* the next one: its address alone, and the asking */
	writes = 0;
	hakios_exynos_scan_show(0xc0804000u, 828, 1792, 3328, 255);
	CHECK(writes == 3 && *reg(FETCH(5) + F_BASE) == 0xc0804000u);
	/* back to the firmware's own, whose channel was left alone */
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	CHECK(*reg(DECON + DATA_PATH_1) == (0x00543210u & ~(7u << 20)));
	CHECK(*reg(FETCH(0) + F_BASE) == FB && *reg(FETCH(5) + F_BASE) == 0xc0804000u);
}

static void
the_filter_adds_up(void)
{
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	for (unsigned p = 0; p < PHASES; p++) {
		for (unsigned x = 0; x < 2; x++) {
			int32_t h = 0, v = 0;

			for (unsigned t = 0; t < 8; t++) {
				h += (int32_t)*reg(SCALE(5) + S_H_COEF(p, t, x));
			}
			for (unsigned t = 0; t < 4; t++) {
				v += (int32_t)*reg(SCALE(5) + S_V_COEF(p, t, x));
				CHECK(*reg(SCALE(5) + S_V_COEF(p, t, x)) == *reg(SCALE(5) + S_H_COEF(p, t + 2, x)));
			}
			CHECK(h == 512 && v == 512);
		}
	}
	CHECK(*reg(SCALE(5) + S_H_COEF(0, 3, 0)) == 512 && *reg(SCALE(5) + S_V_COEF(0, 1, 0)) == 512);    /* on a pixel: that one */
	for (unsigned t = 0; t < 8; t++) {              /* half way: the same from both sides */
		CHECK(*reg(SCALE(5) + S_H_COEF(8, t, 0)) == *reg(SCALE(5) + S_H_COEF(8, 7 - t, 0)));
	}
	CHECK(*reg(SCALE(5) + S_H_COEF(8, 3, 0)) == 288 && (int32_t)*reg(SCALE(5) + S_H_COEF(8, 2, 0)) == -32);
}

static void
the_colours(void)
{
	const int64_t one = 1ll << 32, warm[9] = { one, 0, 0, 0, one / 2, 0, 0, 0, one / 4 }, as_it_is[9] = { one, 0, 0, 0, one, 0, 0, 0, one };
	const int64_t none[9] = { 0 };

	CHECK(!hakios_exynos_colour(warm));                     /* (no panel of ours yet) */
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	hakios_exynos_scan_show(0xc0004000u, 828, 1792, 3328, 255);
	CHECK((*reg(DECON + UPDATE_REQ) & UPDATE_COLOUR) == 0); /* nobody asked for any */
	CHECK((*reg(DECON + DATA_PATH_2) & THROUGH) == 0);
	CHECK(!hakios_exynos_colour(none));
	CHECK(hakios_exynos_colour(warm));
	CHECK((*reg(DECON + C_CONTROL) & C_CURVES) == 0);       /* with the next frame */
	hakios_exynos_scan_show(0xc0804000u, 828, 1792, 3328, 255);
	CHECK((*reg(DECON + UPDATE_REQ) & UPDATE_COLOUR) != 0);
	CHECK((*reg(DECON + C_CONTROL) & C_CURVES) != 0 && (*reg(DECON + DATA_PATH_2) & THROUGH) == THROUGH_COLOUR);
	CHECK(*reg(DECON + C_SIZE) == (3088u << 16 | 1440u));
	CHECK(*reg(DECON + C_CURVE(0, 0)) == 16u << 16 && *reg(DECON + C_CURVE(0, 32)) == 1024);
	const uint32_t green = *reg(DECON + C_CURVE(1, 32)), blue = *reg(DECON + C_CURVE(2, 32));
	CHECK(green > 740 && green < 755);                      /* half the light: 0.73 of the number */
	CHECK(blue > 540 && blue < 555);
	*reg(DECON + UPDATE_REQ) = 0;
	hakios_exynos_scan_show(0xc0004000u, 828, 1792, 3328, 255);
	CHECK((*reg(DECON + UPDATE_REQ) & UPDATE_COLOUR) == 0); /* the same: not written again */
	CHECK(hakios_exynos_colour(as_it_is));
	hakios_exynos_scan_show(0xc0804000u, 828, 1792, 3328, 255);
	CHECK((*reg(DECON + C_CONTROL) & C_CURVES) == 0 && (*reg(DECON + DATA_PATH_2) & THROUGH) == 0);
}

static void
the_light(void)
{
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	hakios_exynos_scan_show(0xc0004000u, 828, 1792, 3328, 100);
	CHECK(*reg(DECON + WIN_CONTROL_0(5)) == (100u << 16 | 0xdu << 8 | 2));
	CHECK(*reg(DECON + WIN_CONTROL_1(5)) == (6u << 24 | 6u << 8));
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	CHECK((*reg(DECON + WIN_CONTROL_0(5)) >> 16 & 0xff) == 255);
	*reg(FETCH(5) + F_IRQ) = 1u << 21 | 1u << 16;
	CHECK(hakios_exynos_scan_errors() == 1u << 21);
	CHECK(hakios_exynos_scan_errors() == 0);
}

/* what the unit makes of an address, by its table */
static uint64_t
through(uint32_t at)
{
	return (table[at >> 20] & 7) == 2 ? (uint64_t)(table[at >> 20] & ~0xffffu) << 4 | (at & 0xfffff) : 0;
}

static void
frames_above_4_gb(void)
{
	const uint64_t frame = 0x8a5300000ull, second = 0x9c0000000ull;
	struct timespec before, after;
	long waited;
	uint32_t at;

	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	writes = 0;                                     /* a unit that is not the one known: nothing changed */
	CHECK(!hakios_exynos_scan_reach(frame, 0x5c4000) && writes == 0);
	*reg(UNIT + U_CAN) = U_CAN_MORE;
	*reg(UNIT + U_CAN_1) = U_HAS_VM | 4u << 4;
	CHECK(!hakios_exynos_scan_reach(frame + 0x4000, 0x5c4000) && writes == 0);
	*reg(UNIT + U_FAULTS) = 2;                      /* on, it does not find the framebuffer: off again, as it was */
	CHECK(!hakios_exynos_scan_reach(frame, 0x5c4000) && *reg(UNIT + U_CTRL) == U_OFF && *reg(UNIT + U_CTRL_VM) == U_OFF);
	*reg(UNIT + U_FAULTS) = 0;
	CHECK(hakios_exynos_scan_reach(frame, 0x5c4000) && hakios_exynos_scan_reach(second, 0x1200000));
	CHECK(kvtophys((vm_offset_t)table) == TABLE_PHYS && table + ENTRIES <= room + 2 * ENTRIES);
	CHECK(*reg(UNIT + U_CTRL) == U_ON && *reg(UNIT + U_CTRL_VM) == U_ON);
	CHECK(*reg(UNIT + U_VM + U_TABLE) == TABLE_PHYS >> 12 && *reg(UNIT + U_VM + U_FORGET) == 1);
	CHECK(*reg(UNIT + U_TLB(0, 4)) == 0x0a && *reg(UNIT + U_TLB(2, 4)) == 0xaa && *reg(UNIT + U_TLB(2, 8)) == 0x10100);
	CHECK(*reg(UNIT + U_TLB(3, 0x14)) == 0x1c0014 && *reg(UNIT + U_TLB(4, 0x14)) == 0);     /* (four parts here) */
	CHECK(through(FB) == FB && through(FB + 1440 * 3088 * 4 - 1) == FB + 1440 * 3088 * 4 - 1);
	hakios_exynos_scan_show(frame + 0x4000, 828, 1792, 3328, 255);
	at = *reg(FETCH(5) + F_BASE);
	CHECK(through(at) == frame + 0x4000 && through(at + 0x5bffff) == frame + 0x5c3fff);
	hakios_exynos_scan_show(second, 1440, 3088, 5760, 255);
	CHECK(through(*reg(FETCH(5) + F_BASE)) == second && through(*reg(FETCH(5) + F_BASE) + 0x11fffff) == second + 0x11fffff);
	at = *reg(FETCH(5) + F_BASE);
	*reg(DECON + UPDATE_REQ) = 0;
	hakios_exynos_scan_show(0x880000000ull, 828, 1792, 3328, 255);          /* memory nobody put in reach */
	CHECK(*reg(FETCH(5) + F_BASE) == at && hakios_exynos_scan_taken());
	*reg(UNIT + U_FAULTS) = 2;
	CHECK(hakios_exynos_scan_errors() == FAULT && *reg(UNIT + U_FAULTS_SEEN) == 2);
	*reg(UNIT + U_FAULTS) = 0;
	/* the way back: the firmware's framebuffer, waited for, then the unit off */
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	clock_gettime(CLOCK_MONOTONIC, &before);
	hakios_exynos_scan_stop();
	clock_gettime(CLOCK_MONOTONIC, &after);
	waited = (after.tv_sec - before.tv_sec) * 1000000 + (after.tv_nsec - before.tv_nsec) / 1000;
	CHECK(*reg(UNIT + U_CTRL) == U_OFF && *reg(UNIT + U_CTRL_VM) == U_OFF && waited >= 50000);
	writes = 0;
	hakios_exynos_scan_stop();
	CHECK(writes == 0);
}

static void
left_alone(void)
{
	writes = 0;
	CHECK(!hakios_exynos_scan_start(FB + 0x1000, 1440, 3088));
	CHECK(!hakios_exynos_scan_start(FB, 1080, 2316));
	*reg(DECON + DATA_PATH_0) = 0;
	CHECK(!hakios_exynos_scan_start(FB, 1440, 3088));
	phone.soc = "sm7325";
	CHECK(!hakios_exynos_scan_start(FB, 1440, 3088));
	CHECK(writes == 0);
}

static bool no_interrupts;
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*h)(void *context, uint32_t intid), void *context __unused)
{
	CHECK(intid == 285 || intid == 286);
	CHECK(!edge);
	handler[intid - 285] = h;
	return no_interrupts ? KERN_FAILURE : KERN_SUCCESS;
}

/* What the interrupts tell of the panel's refresh: its number, when it began, how long a frame took to send. */
static void
the_panels_refresh(void)
{
	uint32_t count;
	uint64_t began, sending, ms;

	nanoseconds_to_absolutetime(1000000, &ms);
	*reg(DECON + INT_PENDING) = 0x3000;
	CHECK(!hakios_exynos_refresh(&count, &began, &sending));
	CHECK(hakios_exynos_refresh_start());
	CHECK((*reg(DECON + INT_ENABLE) & 0x3001) == 0x3001 && (*reg(DECON + INT_PENDING) & 0x3000) == 0);
	CHECK(!hakios_exynos_refresh(&count, &began, &sending));        /* (none came yet) */
	for (unsigned i = 0; i < 500; i++) {
		const uint64_t at = clock_now;

		*reg(DECON + INT_PENDING) |= INT_FRAME_BEGUN;
		handler[1](NULL, 286);
		CHECK((*reg(DECON + INT_PENDING) & INT_FRAME_BEGUN) == 0);
		clock_now += 9 * ms;
		*reg(DECON + INT_PENDING) |= INT_FRAME_DONE;
		handler[0](NULL, 285);
		CHECK(hakios_exynos_refresh(&count, &began, &sending) && count == i + 1 && began == at && sending == 9 * ms);
		clock_now += 7 * ms;
	}
	clock_now += 300 * ms;
	CHECK(!hakios_exynos_refresh(&count, &began, &sending));        /* (long ago: not to be gone by) */
	for (unsigned i = 0; i < 400; i++) {                            /* one that does not go away is shut */
		handler[1](NULL, 286);
	}
	CHECK((*reg(DECON + INT_ENABLE) & (INT_FRAME_BEGUN | INT_FRAME_DONE)) == 0);
	refresh_ours = false;
	no_interrupts = true;
	CHECK(!hakios_exynos_refresh_start());
	phone.soc = "sm7325";
	no_interrupts = false;
	CHECK(!hakios_exynos_refresh_start());
}

/* The panel's registers as Samsung's kernel left them on the phone, each way ("to120", "to60": its log). */
static void
as_samsung_sets_it(bool at_120hz)
{
	static const struct { uint8_t at, offset, length; const char *value[2]; } said[] = {
		{ 0x2a, 0, 4, { "\x00\x00\x05\x9f", "\x00\x00\x04\x37" } }, { 0x2b, 0, 4, { "\x00\x00\x0c\x0f", "\x00\x00\x09\x0b" } },
		{ 0xba, 0, 1, { "\x01", "\x02" } }, { 0xb9, 0, 5, { "\x09\x0c\x20\x0c\x3f", "\x09\x0c\x20\x0c\x3f" } },
		{ 0xbd, 6, 9, { "\x00\x01\x00\x00\x01\x00\x00\x00\x00", "\x00\x00\x10\x00\x01\x00\x00\x00\x01" } },
		{ 0xbd, 0x13, 1, { "\x41", "\x41" } },
		{ 0xf2, 0, 17, { "\xc3\xb4\x04\x14\x01\x20\x00\x10\x10\x00\x14\xbc\x20\x00\x30\x0f\xe0",
		    "\xc1\xb4\x04\x00\x01\x20\x00\x10\x10\x00\x14\xbc\x20\x00\x10\x10\x00" } },
		{ 0x6a, 0x12, 2, { "\x00\x0f", "\x21\x0f" } },
		{ 0xb1, 0x2b, 2, { "\x0c\x60", "\x0c\x60" } }, { 0xb1, 0x3d, 2, { "\x0c\x60", "\x0c\x60" } },
		{ 0xb1, 0x43, 2, { "\x0c\x40", "\x0c\x40" } }, { 0xb1, 0x55, 2, { "\x0c\x40", "\x0c\x40" } },
		{ 0xb1, 0x3f, 2, { "\x0c\x22", "\x0c\x22" } }, { 0xb1, 0x57, 2, { "\x0c\x02", "\x0c\x02" } },
		{ 0xb1, 0x41, 2, { "\x02\x00", "\x02\x00" } }, { 0xb1, 0x59, 2, { "\x01\xf8", "\x01\xf8" } },
		{ 0x60, 0, 2, { "\x00\x00", "\x08\x00" } }, { 0xf7, 0, 1, { "\x0f", "\x0f" } },
	};

	for (unsigned i = 0; i < sizeof(said) / sizeof(said[0]); i++) {
		if (memcmp(panel.reg[said[i].at] + said[i].offset, said[i].value[at_120hz], said[i].length) != 0) {
			fprintf(stderr, "register %02x at %02x\n", said[i].at, said[i].offset);
			CHECK(!"the panel's register");
		}
	}
	CHECK(!panel.open && panel.dsc);
	CHECK(memcmp(panel.pps + 6, at_120hz ? "\x09\x0c\x04\x38\x00\xc1\x02\x1c\x02\x1c\x02\x00\x02\x0e\x00\x20\x12\xd7\x00\x07" :
	    "\x0c\x10\x05\xa0\x00\xc1\x02\xd0\x02\xd0\x02\x00\x02\x68\x00\x20\x15\x8b\x00\x0a", 20) == 0);
	CHECK(panel.pps[0] == 0x11 && panel.pps[32] == 0x18 && panel.pps[86] == 0x6b && panel.pps[87] == 0xf4 && panel.pps[88] == 0);
	/* (its voltages: the first row, or the fourth; seven 0 between them and the last) */
	for (unsigned i = 0; i < 14; i++) {
		CHECK(panel.reg[0xf4][0x29 + i] == (at_120hz ? 0x60 : 0x30) + i);
	}
	CHECK(panel.reg[0xf4][0x29 + 14] == 0 && panel.reg[0xf4][0x3d] == 0 && panel.reg[0xf4][0x3e] == (at_120hz ? 3 : 5));
}

static void
panel_at_120(void)
{
	static uint32_t before[sizeof(regs) / sizeof(regs[0])];
	uint32_t count;
	uint64_t began, sending;

	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	memcpy(before, regs, sizeof(regs));
	passing = true;
	CHECK(hakios_exynos_scan_fast());
	as_samsung_sets_it(true);
	CHECK(at_120() && panel.torn == 0);
	/* the controller and the link: what Samsung's rules make of 1080x2316 */
	CHECK(*reg(DECON + 0x0a0) == 0x090c0438 && *reg(DECON + 0x200) == 0x090c0438 && *reg(DECON + 0x120) == 0x090c00b4);
	CHECK(*reg(DECON + 0x124) == 0xb4 && *reg(DECON + 0x128) == 0x00c100b4 && *reg(DECON + WIN_END(5)) == (2315u << 16 | 1079));
	for (unsigned e = 0x4000; e <= 0x5000; e += 0x1000) {
		CHECK(*reg(DECON + e + 0x0c) == 0x30b4 && *reg(DECON + e + 0x24) == 0x3080090c && *reg(DECON + e + 0x28) == 0x021c00c1);
		CHECK(*reg(DECON + e + 0x2c) == 0x021c021c && *reg(DECON + e + 0x30) == 0x020001b4 && *reg(DECON + e + 0x34) == 0x002012d7);
		CHECK(*reg(DECON + e + 0x38) == 0x0007000c && *reg(DECON + e + 0x3c) == 0x00800087 && *reg(DECON + e + 0x40) == 0x180010f0);
	}
	CHECK(*reg(LINK + 0x30) == 2316 && *reg(LINK + 0x34) == 0x1e56 && *reg(LINK + 0x38) == 360 && *reg(LINK + 0x3c) == (2316u << 16 | 360));
	CHECK(*reg(LINK + 0x78) == (540u << 16 | 540) && *reg(LINK + 0x84) == 21 && *reg(LINK + 0x88) == (5789u << 16 | 6703));
	/* the firmware's framebuffer goes through the scaler, all of it */
	CHECK((*reg(DECON + DATA_PATH_1) >> 20 & 7) == SCALER && *reg(FETCH(5) + F_BASE) == FB);
	CHECK(*reg(SCALE(5) + S_IMG_SIZE) == (3088u << 16 | 1440) && *reg(SCALE(5) + S_SCALED_SIZE) == (2316u << 16 | 1080));
	CHECK(*reg(SCALE(5) + S_H_RATIO) == (4u << 20) / 3 && *reg(SCALE(5) + S_V_RATIO) == (4u << 20) / 3);
	/* and the window server's */
	hakios_exynos_scan_show(0xc0004000u, 828, 1792, 3328, 255);
	CHECK(*reg(SCALE(5) + S_SCALED_SIZE) == (2316u << 16 | 1080) && *reg(SCALE(5) + S_H_RATIO) == (828u << 20) / 1080);
	CHECK(hakios_exynos_refresh(&count, &began, &sending) && !hakios_exynos_scan_fast());
	/* the way back: everything as it was found, for the loader */
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	CHECK((*reg(DECON + DATA_PATH_1) >> 20 & 7) == SCALER);
	hakios_exynos_scan_stop();
	as_samsung_sets_it(false);
	CHECK(!at_120() && panel.torn == 0 && (*reg(DECON + DATA_PATH_1) >> 20 & 7) == 0 && *reg(DECON + TRIGGER) == 0x1001);
	for (vm_offset_t a = DECON; a < DECON + DECON_SIZE; a += 4) {
		if (*reg(a) != before[(a - FIRST) / 4] && a != DECON + INT_ENABLE && a != DECON + UPDATE_REQ && a != DECON + INT_PENDING) {
			fprintf(stderr, "%llx: %x, was %x\n", (unsigned long long)a, *reg(a), before[(a - FIRST) / 4]);
			CHECK(!"put back");
		}
	}
	for (vm_offset_t a = LINK + 0x30; a < LINK + 0x90; a += 4) {
		CHECK(*reg(a) == before[(a - FIRST) / 4] || a == LINK + L_HAPPENED);
	}
}

/* whatever is not as it should be: the panel stays, or goes back to, what it was */
static void
panel_stays_at_60(void)
{
	CHECK(!hakios_exynos_scan_fast());                      /* (nothing started) */
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	passing = true;
	*reg(DECON + 0x5034) ^= 1;                              /* an encoder set another way */
	CHECK(!hakios_exynos_scan_fast() && panel.packets == 0 && *reg(DECON + TRIGGER) == 0x1001);
	*reg(DECON + 0x5034) ^= 1;
	CHECK(!hakios_exynos_scan_fast());                      /* (looked at once a start) */
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	panel.id[2] = 0x51;                                     /* an older panel */
	CHECK(!hakios_exynos_scan_fast() && panel.packets == 0 && *reg(DECON + TRIGGER) == 0x1001);
	panel.id[2] = 0x56;
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	*reg(LINK + L_TE_STABLE) = 7;                           /* (this may be otherwise) */
	panel.lazy = true;                                      /* it takes the commands and refreshes as before */
	CHECK(!hakios_exynos_scan_fast());
	as_samsung_sets_it(false);
	CHECK(!fast && panel_w == 1440 && *reg(DECON + 0xa0) == 0x0c1005a0 && *reg(LINK + L_TE_STABLE) == 7 && panel.torn == 0);
	CHECK((*reg(DECON + DATA_PATH_1) >> 20 & 7) == 0 && *reg(DECON + TRIGGER) == 0x1001);
}

/* a flash chip that is not written: the panel keeps the voltages it has */
static void
no_voltages(void)
{
	flash.cell[3]++;
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	passing = true;
	CHECK(hakios_exynos_scan_fast() && !panel_voltages_known);
	CHECK(at_120() && panel.reg[0xf4][0x29] == 0 && panel.torn == 0);
}

/* a link that takes nothing: the trigger is let go again, and nobody waits for ever */
static void
a_dead_link(void)
{
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	passing = true;
	panel.deaf = true;
	CHECK(!hakios_exynos_scan_fast());
	CHECK(!fast && *reg(DECON + TRIGGER) == 0x1001 && *reg(DECON + 0xa0) == 0x0c1005a0);
}

static unsigned light_now(void) { return (unsigned)panel.reg[0x51][0] << 8 | panel.reg[0x51][1]; }

/* How bright the panel is: told between two frames, at 60 and at 120, S-Boot's again at the end. */
static void
the_panels_light(void)
{
	panel.reg[0x51][0] = 1;
	panel.reg[0x51][1] = 0x23;
	CHECK(hakios_exynos_panel_light(500) == 0);             /* (the controller is not looked at yet) */
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	passing = true;
	CHECK(hakios_exynos_panel_light(500) == 1 && light_now() == 500 && light_found == 0x123 && !panel.open);
	CHECK(*reg(DECON + TRIGGER) == 0x1001);
	CHECK(hakios_exynos_refresh_start() && hakios_exynos_scan_fast() && at_120() && light_now() == 500);
	CHECK(hakios_exynos_panel_light(5) == 1 && light_now() == 5 && hakios_exynos_panel_light(4000) == 1 && light_now() == 0x3ff);
	CHECK(panel.torn == 0 && *reg(DECON + TRIGGER) == 0x1001 && link_taken == 0);
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	hakios_exynos_scan_stop();
	CHECK(light_now() == 0x123 && !at_120() && panel.torn == 0 && *reg(DECON + TRIGGER) == 0x1001);
	passing = false;
}

/* Another panel is told nothing, and the caller that it need not ask again. */
static void
another_panels_light(void)
{
	panel.id[2] = 0x51;
	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	passing = true;
	CHECK(hakios_exynos_panel_light(500) == -1 && panel.packets == 0 && hakios_exynos_panel_light(500) == -1);
	CHECK(!hakios_exynos_scan_fast() && *reg(DECON + TRIGGER) == 0x1001);
	passing = false;
}

/* A picture that stands is sent a few times and no more; the next one is sent at once, the firmware's framebuffer always. */
static void
a_picture_that_stands(void)
{
	uint32_t count, before;
	uint64_t began, sending;

	CHECK(hakios_exynos_scan_start(FB, 1440, 3088));
	CHECK(hakios_exynos_refresh_start());
	passing = true;
	the_time_goes(1000000000);
	CHECK(refresh.count > 50 && *reg(DECON + TRIGGER) == 0x1001);
	hakios_exynos_scan_show(0x90000000ull, 828, 1792, 3328, 255);
	before = refresh.count;
	the_time_goes(1000000000);
	CHECK(refresh.count == before + STILL_FRAMES && *reg(DECON + TRIGGER) == 0x1011);
	CHECK(!hakios_exynos_refresh(&count, &began, &sending));
	before = refresh.count;
	CHECK(hakios_exynos_panel_light(300) == 1 && light_now() == 300 && *reg(DECON + TRIGGER) == 0x1011);    /* (its light can be changed) */
	the_time_goes(100000000);
	CHECK(refresh.count == before);
	hakios_exynos_scan_show(0x90800000ull, 828, 1792, 3328, 255);
	CHECK(*reg(DECON + TRIGGER) == 0x1001);
	the_time_goes(40000000);
	CHECK(hakios_exynos_scan_taken() && hakios_exynos_refresh(&count, &began, &sending) && count > before);
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 0);       /* (dark: nothing to send either) */
	the_time_goes(1000000000);
	CHECK(*reg(DECON + TRIGGER) == 0x1011);
	hakios_exynos_scan_show(FB, 1440, 3088, 5760, 255);
	hakios_exynos_scan_stop();
	before = refresh.count;
	CHECK(*reg(DECON + TRIGGER) == 0x1001);
	passing = false;
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = {
		{ "the_frame_is_scaled", the_frame_is_scaled }, { "the_filter_adds_up", the_filter_adds_up }, { "the_light", the_light }, { "the_colours", the_colours },
		{ "frames_above_4_gb", frames_above_4_gb }, { "left_alone", left_alone }, { "the_panels_refresh", the_panels_refresh },
		{ "panel_at_120", panel_at_120 }, { "panel_stays_at_60", panel_stays_at_60 }, { "no_voltages", no_voltages },
		{ "a_dead_link", a_dead_link }, { "the_panels_light", the_panels_light }, { "another_panels_light", another_panels_light },
		{ "a_picture_that_stands", a_picture_that_stands },
	};

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		if (argc < 2) {
			printf("%s\n", all[i].name);
		} else if (strcmp(argv[1], all[i].name) == 0) {
			sboot();
			all[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
		}
	}
	return failures != 0;
}
