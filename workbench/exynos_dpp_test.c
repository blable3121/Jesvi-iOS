/*
 * The Exynos 990's display controller as the display driver uses it (drivers/board/exynos_dpp.c), over made-up registers
 * set as S-Boot leaves them: the window found and fed from the channel with the scaler, a picture's size and address, the
 * light, the way back to the firmware's own, frames above 4 GB seen through the memory unit, and a controller that is not
 * set that way left alone.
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
#define mach_absolute_time()    (clock_now)
static vm_offset_t room_at(void);
uint64_t kvtophys(vm_offset_t va) { return ROOM_PHYS + (va - room_at()); }
#include "board/exynos_dpp.c"
static vm_offset_t room_at(void) { return (vm_offset_t)room; }

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#define FIRST   0x19041000ull
static uint32_t regs[0xc8000 / 4];
static unsigned writes;
static uint32_t *reg(vm_offset_t a) { return &regs[(a - FIRST) / 4]; }
uint32_t hakios_test_rd(vm_offset_t a) { return *reg(a); }
void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	writes++;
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

static void (*handler[2])(void *, uint32_t);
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

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = {
		{ "the_frame_is_scaled", the_frame_is_scaled }, { "the_filter_adds_up", the_filter_adds_up }, { "the_light", the_light },
		{ "frames_above_4_gb", frames_above_4_gb }, { "left_alone", left_alone }, { "the_panels_refresh", the_panels_refresh },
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
