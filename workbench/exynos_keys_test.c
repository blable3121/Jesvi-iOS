/*
 * The Exynos phones' keys (drivers/board/exynos_keys.c) over two made-up registers: which level is which key, one held
 * from the start not believed, a bounce not reported, and the way back to the loader.
 */
#include <stdarg.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
#include "board/exynos_keys.c"

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static struct hakios_board phone = { .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void loader_return(void) { }

static uint32_t gpa0 = 0xff, gpa2 = 0xff;
uint32_t hakios_test_rd(vm_offset_t a) { return a == 0x15850004 ? gpa0 : a == 0x15850044 ? gpa2 : 0xdead; }
void hakios_test_wr(vm_offset_t a __unused, uint32_t v __unused) { CHECK(!"it writes nothing"); }

static unsigned posts, last_type, last_key;
void
hakios_touch_post(uint32_t type, uint32_t key, uint32_t x __unused, uint32_t y __unused)
{
	posts++;
	last_type = type;
	last_key = key;
}

static bool
looks(unsigned n)
{
	bool back = false;

	while (n-- != 0) {
		back |= look_at_all();
	}
	return back;
}

int
main(int argc, char **argv __unused)
{
	if (argc < 2) {
		printf("the_keys\n");
		return 0;
	}
	pins = PINCTRL_ALIVE;
	gpa2 &= ~(1u << 4);                     /* power held as it starts */
	looks(50);
	CHECK(posts == 0);
	gpa2 = 0xff;
	looks(2);
	CHECK(posts == 0);
	gpa2 &= ~(1u << 4);
	looks(1);
	CHECK(posts == 0);                      /* one look is not enough */
	looks(1);
	CHECK(posts == 1 && last_type == HAKIOS_BUTTON_DOWN && last_key == HAKIOS_BUTTON_LOCK);
	gpa2 = 0xff;
	looks(2);
	CHECK(posts == 2 && last_type == HAKIOS_BUTTON_UP);
	gpa0 &= ~(1u << 3);
	looks(5);
	CHECK(posts == 3 && last_type == HAKIOS_BUTTON_DOWN && last_key == HAKIOS_BUTTON_VOLUME_UP);
	gpa0 = 0xff;
	looks(1);
	gpa0 &= ~(1u << 3);                     /* a bounce */
	looks(5);
	CHECK(posts == 3);
	gpa0 = 0xff;
	looks(2);
	CHECK(posts == 4 && last_type == HAKIOS_BUTTON_UP);
	gpa0 = 0xff & ~(1u << 4);
	looks(2);
	CHECK(posts == 5 && last_type == HAKIOS_BUTTON_DOWN && last_key == HAKIOS_BUTTON_VOLUME_DOWN);
	CHECK(!looks(400));                     /* volume down alone does nothing more */
	gpa2 &= ~(1u << 4);
	CHECK(!looks(ESCAPE_LOOKS - 5));
	CHECK(looks(10));
	fprintf(stderr, "exynos_keys_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
