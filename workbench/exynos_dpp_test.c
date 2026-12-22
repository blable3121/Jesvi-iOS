/*
 * The Exynos 990's display controller as the display driver uses it (drivers/board/exynos_dpp.c), over made-up registers
 * set as S-Boot leaves them: the window found and fed from the channel with the scaler, a picture's size and address, the
 * light, the way back to the firmware's own, and a controller that is not set that way left alone.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
#define __builtin_arm_dsb(kind)                 ((void)(kind))
#include "board/exynos_dpp.c"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#define FIRST   0x19041000ull
static uint32_t regs[0x56000 / 4];
static unsigned writes;
static uint32_t *reg(vm_offset_t a) { return &regs[(a - FIRST) / 4]; }
uint32_t hakios_test_rd(vm_offset_t a) { return *reg(a); }
void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	writes++;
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

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } all[] = {
		{ "the_frame_is_scaled", the_frame_is_scaled }, { "the_filter_adds_up", the_filter_adds_up }, { "the_light", the_light },
		{ "left_alone", left_alone },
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
