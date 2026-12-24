/*
 * The Exynos 990 Galaxys' touch screen (drivers/board/sec_ts.c), run as it is against a model of the three pin banks it
 * uses, with two chips on them that speak I2C: the display's power chip, whose other outputs must not be touched, and
 * the touch controller, which answers only while it has both its supplies, says that it has started, and holds its
 * attention line low while events wait. The model is what the driver was written for, not a chip.
 *
 *   sec_ts_driver_test SCENARIO     one scenario a process: the driver keeps its state in statics
 */
#include <semaphore.h>
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#define HAKIOS_MMIO_TEST 1
void hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
#include "board/sec_ts.c"
uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
boolean_t ml_set_interrupts_enabled(boolean_t enable) { (void)enable; return TRUE; }

extern char log_text[];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned accesses;
static volatile int hang_after = -1;            /* the driver's thread stops for good after this many more accesses */
static pthread_t test_thread;

/* ---- pins and wires ----------------------------------------------------------------------------------------- */

static struct bank { uint32_t at, function, level; } gpp1 = { 0x10430020, 0x22222222, 0 }, gpp5 = { 0x10730000, 0x33333333, 0 },
    gpa1 = { 0x15850020, 0xffffffff, 0 };
static uint32_t eint_kind = 0x22222222, eint_mask = 0xff, eint_pending;

struct chip {
	struct bank *bank;
	unsigned scl, sda;
	uint8_t address;
	bool (*there)(void);
	void (*wrote)(const uint8_t *bytes, unsigned count);    /* a transfer's bytes, at its end or at a second start */
	uint8_t (*give)(void);                                  /* the next byte of an answer */
	bool was_scl, was_sda, sda_low, active, reading, first;
	unsigned bit, count, hold;                              /* hold: looks at the clock it is held low for after a byte */
	uint8_t shift, out, in[64];
};

static bool low(const struct chip *c, unsigned pin) { return (c->bank->function >> pin * 4 & 0xf) == 1 && !(c->bank->level >> pin & 1); }
static unsigned stretch, longest_answer;
static bool data_held;                          /* a chip cut off in a byte: holds the touch bus's data line */
static unsigned held_clocks;

static void
wires(struct chip *c)
{
	bool scl = !low(c, c->scl) && c->hold == 0, sda = !(low(c, c->sda) || c->sda_low || (c->address == TOUCH_ADDRESS && data_held));

	CHECK(!((c->bank->function >> c->scl * 4 & 0xf) == 1 && (c->bank->level >> c->scl & 1)), "the clock driven high");
	CHECK(!((c->bank->function >> c->sda * 4 & 0xf) == 1 && (c->bank->level >> c->sda & 1)), "the data line driven high");
	if (c->address == TOUCH_ADDRESS && data_held && scl && !c->was_scl && ++held_clocks == 5) {
		data_held = false;
		sda = !low(c, c->sda);
	}
	if (scl && c->was_scl && c->was_sda != sda) {
		if (c->active && !c->reading && c->count != 0) {
			c->wrote(c->in, c->count);
		}
		c->active = c->first = !sda;    /* a start; or a stop */
		c->reading = c->sda_low = false;
		c->bit = c->count = 0;
	} else if (scl && !c->was_scl && c->active) {
		if (c->bit < 8 && !c->reading) {
			c->shift = (uint8_t)(c->shift << 1 | sda);
		} else if (c->bit == 8 && c->reading && sda) {
			c->active = false;      /* its last byte */
		}
		c->bit++;
	} else if (!scl && c->was_scl && c->active) {
		if (c->bit == 8 && !c->reading) {
			if (c->first) {
				c->active = c->there() && c->shift >> 1 == c->address;
			} else if (c->count < sizeof(c->in)) {
				c->in[c->count++] = c->shift;
			}
			c->sda_low = c->active;
			c->hold = c->active ? stretch : 0;
		} else if (c->bit == 9) {
			c->bit = 0;
			c->reading |= c->first && (c->shift & 1);
			c->first = c->sda_low = false;
			if (c->reading) {
				c->out = c->give();
				c->sda_low = !(c->out & 0x80);
			}
		} else if (c->reading) {
			c->sda_low = c->bit < 8 && !(c->out & 0x80 >> c->bit);
		}
	}
	c->was_scl = scl;
	c->was_sda = !(low(c, c->sda) || c->sda_low || (c->address == TOUCH_ADDRESS && data_held));
}

/* ---- the power chip ----------------------------------------------------------------------------------------- */

static uint8_t power[256] = { [0] = 0x05, [3] = 0x39, [5] = 0x20, [6] = 0x0c };
static uint8_t power_at;
static unsigned power_writes;
static bool power_absent;
static void starts(void);
static bool power_there(void) { return !power_absent; }
static uint8_t power_give(void) { return power[power_at++]; }

static void
power_wrote(const uint8_t *b, unsigned count)
{
	uint8_t before = power[b[0]];

	power_at = b[0];
	if (count < 2) {
		return;
	}
	power_writes++;
	CHECK(count == 2, "%u bytes", count);
	CHECK(b[0] == 3 || b[0] == 5 || b[0] == 6, "register %02x is not the touch screen's", b[0]);
	CHECK(b[0] != 3 || ((before ^ b[1]) & ~6) == 0, "the display's outputs changed: %02x to %02x", before, b[1]);
	CHECK(b[0] != 3 || !(b[1] & 4) || (b[1] & 2), "the analog supply without the other: %02x", b[1]);
	CHECK(b[0] != 5 || !(power[3] & 2), "a voltage changed while it is on");
	CHECK(b[0] != 6 || !(power[3] & 4), "a voltage changed while it is on");
	power[b[0]] = b[1];
	if (b[0] == 3 && (b[1] & 6) == 6 && (before & 6) != 6) {
		CHECK((power[5] & 0x7f) == 0x0c && (power[6] & 0x7f) == 0x0c, "switched on at %02x, %02x", power[5], power[6]);
		starts();
	}
}

/* ---- the touch controller ----------------------------------------------------------------------------------- */

static struct { uint8_t e[16]; } queue[64];
static unsigned queued, sensing, forgets, controller_starts;
static uint8_t touch_command, scan_rate[2], functions_set[2], answer_bytes[16 * 32];
static unsigned answer_at;
static bool touch_absent, held_low, no_interrupt;

static bool touch_there(void) { return !touch_absent && (power[3] & 6) == 6; }
static bool attention_low(void) { return touch_there() && (queued != 0 || held_low); }

static void
queue_event(const uint8_t *e)
{
	if (queued < 64) {
		memcpy(queue[queued++].e, e, 16);
	}
}

static void
starts(void)
{
	static const uint8_t started_event[16] = { 1 | 2 << 2 };

	queued = sensing = 0;
	held_low = false;
	controller_starts++;
	queue_event(started_event);
}

static void
touch_wrote(const uint8_t *b, unsigned count)
{
	static const uint8_t panel[11] = { 0x10, 0, 0x10, 0, 0x05, 0xa0, 0x0c, 0x10 };

	touch_command = b[0];
	answer_at = 0;
	memset(answer_bytes, 0, sizeof(answer_bytes));
	if (b[0] == 0x10) {
		sensing = 1;
	} else if (b[0] == 0x62) {
		queued = 0;
		forgets++;
	} else if (b[0] == 0x30 && count == 3) {
		memcpy(functions_set, b + 1, 2);
	} else if (b[0] == 0x94 && count == 3) {
		memcpy(scan_rate, b + 1, 2);
	} else if (b[0] == 0x21) {
		answer_bytes[0] = 0x80;
	} else if (b[0] == 0x22) {
		memcpy(answer_bytes, "\xac\x37\x91\x0a\x01", 5);
	} else if (b[0] == 0x55) {
		answer_bytes[0] = 0x20;
	} else if (b[0] == 0x23) {
		memcpy(answer_bytes, panel, sizeof(panel));
	}
}

static uint8_t
touch_give(void)
{
	if (answer_at == 0 && touch_command == 0x60 && queued != 0) {
		memcpy(answer_bytes, queue[0].e, 16);
		answer_bytes[7] = (uint8_t)((answer_bytes[7] & 0xc0) | (queued - 1 > 31 ? 31 : queued - 1));
		memmove(queue, queue + 1, --queued * sizeof(queue[0]));
	}
	if (touch_command == 0x61 && answer_at % 16 == 0 && queued != 0) {
		memcpy(answer_bytes + answer_at, queue[0].e, 16);
		memmove(queue, queue + 1, --queued * sizeof(queue[0]));
	}
	longest_answer = answer_at + 1 > longest_answer ? answer_at + 1 : longest_answer;
	return answer_at < sizeof(answer_bytes) ? answer_bytes[answer_at++] : 0;
}

static struct chip power_chip = { .bank = &gpp1, .scl = 0, .sda = 1, .address = POWER_ADDRESS, .there = power_there,
    .wrote = power_wrote, .give = power_give, .was_scl = true, .was_sda = true };
static struct chip touch_chip = { .bank = &gpp5, .scl = 6, .sda = 7, .address = TOUCH_ADDRESS, .there = touch_there,
    .wrote = touch_wrote, .give = touch_give, .was_scl = true, .was_sda = true };

/* ---- the registers ------------------------------------------------------------------------------------------ */

static void (*handler)(void *, uint32_t);
static bool attach_fails;
static bool interrupt_due(void) { return handler != NULL && !no_interrupt && attention_low() && !(eint_mask & 1) && (gpa1.function & 0xf) == 0xf && (eint_kind & 0xf) == 0; }

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*to)(void *, uint32_t), void *context __unused)
{
	CHECK(intid == 40 && !edge, "%u", intid);
	if (attach_fails) {
		return KERN_FAILURE;
	}
	handler = to;
	return KERN_SUCCESS;
}

static void
hang_here(void)
{
	if (hang_after >= 0 && !pthread_equal(pthread_self(), test_thread) && hang_after-- == 0) {
		for (;;) {
			pause();
		}
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t v = 0xdeadbeef;

	hang_here();
	pthread_mutex_lock(&model_lock);
	accesses++;
	for (struct chip *c = &power_chip; c != NULL; c = c == &power_chip ? &touch_chip : NULL) {
		if (a == c->bank->at) {
			v = c->bank->function;
		} else if (a == c->bank->at + 4) {
			if (c->hold != 0 && --c->hold == 0) {
				wires(c);
			}
			v = (c->bank->level & ~(1u << c->scl | 1u << c->sda)) | (uint32_t)(!low(c, c->scl) && c->hold == 0) << c->scl |
			    (uint32_t)c->was_sda << c->sda;
		}
	}
	v = a == gpa1.at ? gpa1.function : a == gpa1.at + 4 ? (0xfeu | !attention_low()) : a == 0x15850704 ? eint_kind :
	    a == 0x15850904 ? eint_mask : a == 0x15850a04 ? eint_pending : v;
	pthread_mutex_unlock(&model_lock);
	CHECK(v != 0xdeadbeef, "a register nobody has: %lx", (unsigned long)a);
	return v;
}

void
hakios_test_wr(vm_offset_t a, uint32_t value)
{
	bool due, known = true;

	hang_here();
	pthread_mutex_lock(&model_lock);
	accesses++;
	if (a == gpp1.at || a == gpp1.at + 4) {
		*(a == gpp1.at ? &gpp1.function : &gpp1.level) = value;
		wires(&power_chip);
	} else if (a == gpp5.at || a == gpp5.at + 4) {
		*(a == gpp5.at ? &gpp5.function : &gpp5.level) = value;
		wires(&touch_chip);
	} else if (a == gpa1.at) {
		gpa1.function = value;
	} else if (a == 0x15850704) {
		eint_kind = value;
	} else if (a == 0x15850904) {
		eint_mask = value;
	} else {
		known = a == 0x15850a04;
	}
	due = interrupt_due();
	pthread_mutex_unlock(&model_lock);
	CHECK(known, "a register nobody has: %lx", (unsigned long)a);
	if (due) {
		handler(NULL, 40);
	}
}

/* ---- what is posted ----------------------------------------------------------------------------------------- */

static struct { uint32_t type, finger, x, y; } posted[256];
static volatile unsigned posts;

void
hakios_touch_post(uint32_t type, uint32_t which, uint32_t x, uint32_t y)
{
	posted[posts % 256].type = type;
	posted[posts % 256].finger = which;
	posted[posts % 256].x = x;
	posted[posts % 256].y = y;
	__atomic_fetch_add(&posts, 1, __ATOMIC_SEQ_CST);
}

static void
send_finger(unsigned action, unsigned n, uint32_t x, uint32_t y, unsigned kind)
{
	uint8_t e[16] = { (uint8_t)(action << 6 | (n + 1) << 2), (uint8_t)(x >> 4), (uint8_t)(y >> 4), (uint8_t)((x & 0xf) << 4 | (y & 0xf)),
	    10, 10, (uint8_t)(kind >> 2 << 6), (uint8_t)((kind & 3) << 6) };
	bool due;

	pthread_mutex_lock(&model_lock);
	CHECK(sensing, "a finger on a controller that was not told to look for one");
	queue_event(e);
	due = interrupt_due();
	pthread_mutex_unlock(&model_lock);
	if (due) {
		handler(NULL, 40);
	}
}

static bool
within(unsigned ms, bool (*what)(void))
{
	for (unsigned i = 0; i < ms * 4 && !what(); i++) {
		usleep(250);
	}
	return what();
}

static unsigned wanted;
static bool posts_there(void) { return posts >= wanted; }
static bool ready(void) { return strstr(log_text, "touch screen ready") != NULL; }
static bool given_up(void) { return strstr(log_text, "no touch screen in this run") != NULL; }

static void
expect(unsigned at, uint32_t type, uint32_t which, uint32_t x, uint32_t y)
{
	wanted = at + 1;
	CHECK(within(2000, posts_there), "post %u never came (%u did)", at, posts);
	CHECK(posted[at].type == type && posted[at].finger == which && posted[at].x == x && posted[at].y == y,
	    "post %u: %u %u %u %u", at, posted[at].type, posted[at].finger, posted[at].x, posted[at].y);
}

static uint32_t place(uint32_t v) { return v >= 4095 ? 65535 : v * 65535 / 4095; }

static void
a_touch(void)
{
	unsigned n = posts;

	send_finger(1, 0, 100, 4000, 0);
	expect(n, HAKIOS_TOUCH_DOWN, 0, place(100), place(4000));
	send_finger(2, 0, 101, 4000, 0);
	expect(n + 1, HAKIOS_TOUCH_MOVE, 0, place(101), place(4000));
	send_finger(3, 0, 0, 0, 0);
	expect(n + 2, HAKIOS_TOUCH_UP, 0, place(101), place(4000));
}

static void
comes_up(const char *arguments)
{
	boot_args = arguments;
	hakios_sec_ts_init();
	CHECK(within(8000, ready), "not ready: %s", log_text);
	CHECK(sensing && functions_set[0] == 0x61 && scan_rate[0] == 1, "told to sense: %u, %02x", sensing, functions_set[0]);
}

/* ---- the scenarios ------------------------------------------------------------------------------------------ */

static void
not_asked_for(void)
{
	boot_args = "";
	hakios_sec_ts_init();
	hakios_sec_ts_quiesce();
	usleep(20000);
	CHECK(accesses == 0, "%u accesses", accesses);
}

static void
from_cold(void)
{
	uint32_t f1 = gpp1.function, f5 = gpp5.function, a1 = gpa1.function;
	unsigned n;

	comes_up("touchscreen=1 touch_scan=2");
	CHECK(power[3] == 0x3f && scan_rate[1] == 2, "outputs %02x, rate %u", power[3], scan_rate[1]);
	CHECK(gpp1.function == f1, "the power bus is given back: %x", gpp1.function);
	a_touch();
	CHECK(interrupts != 0, "no interrupt");
	n = posts;
	send_finger(1, 0, 10, 20, 0);           /* two fingers, one a palm; a hover that is no touch */
	send_finger(1, 3, 4095, 4095, 5);
	send_finger(1, 4, 5, 5, 1);
	expect(n + 1, HAKIOS_TOUCH_DOWN, 3, 65535, 65535);
	send_finger(2, 0, 10, 20, 0);           /* it has not moved: not said */
	send_finger(3, 3, 0, 0, 0);
	expect(n + 2, HAKIOS_TOUCH_UP, 3, 65535, 65535);
	send_finger(3, 0, 0, 0, 0);
	expect(n + 3, HAKIOS_TOUCH_UP, 0, place(10), place(20));
	usleep(20000);
	CHECK(posts == n + 4, "%u posts", posts - n);
	hakios_sec_ts_quiesce();
	CHECK((power[3] & 6) == 0 && (power[3] & ~6) == 0x39, "off again, the display on: %02x", power[3]);
	CHECK(gpp1.function == f1 && gpp5.function == f5 && gpa1.function == a1, "the pins as found: %x %x %x", gpp1.function, gpp5.function, gpa1.function);
	CHECK(eint_mask & 1, "its interrupt off");
}

static void
found_running(void)
{
	power[3] = 0x3f;
	comes_up("touchscreen=1 touch_flip=3");
	CHECK(power_writes == 0 && controller_starts == 0, "%u writes", power_writes);
	send_finger(1, 1, 0, 4095, 0);
	expect(0, HAKIOS_TOUCH_DOWN, 1, 65535, 0);
	hakios_sec_ts_quiesce();
	CHECK(power[3] == 0x3f, "left on as found: %02x", power[3]);
}

static void
many_at_once(void)
{
	comes_up("touchscreen=1");
	pthread_mutex_lock(&model_lock);
	for (unsigned i = 0; i < 32; i++) {
		uint8_t e[16] = { (uint8_t)((i == 0 ? 1 : 2) << 6 | 1 << 2), (uint8_t)i, 1 };

		queue_event(e);
	}
	pthread_mutex_unlock(&model_lock);
	expect(31, HAKIOS_TOUCH_MOVE, 0, place(31 * 16), place(16));
	CHECK(posts == 32 && longest_answer == 31 * 16, "%u posts, %u bytes", posts, longest_answer);
}

static void
no_interrupt_to_be_had(void)
{
	attach_fails = true;
	comes_up("touchscreen=1");
	a_touch();
}

static void
interrupt_never_comes(void)
{
	no_interrupt = true;
	comes_up("touchscreen=1");
	a_touch();
	CHECK(interrupts == 0, "%u", interrupts);
}

static void
holds_the_clock(void)
{
	stretch = 40;                           /* after every byte */
	data_held = true;                       /* and it was cut off in a byte before this run */
	comes_up("touchscreen=1");
	a_touch();
	CHECK(strstr(log_text, "free after 5 clocks") != NULL, "%s", log_text);
}

static void
starts_again_by_itself(void)
{
	static const uint8_t again[16] = { 1 | 2 << 2, 0, 0x20 };

	comes_up("touchscreen=1");
	send_finger(1, 2, 7, 7, 0);
	expect(0, HAKIOS_TOUCH_DOWN, 2, place(7), place(7));
	pthread_mutex_lock(&model_lock);
	sensing = 0;
	queue_event(again);
	pthread_mutex_unlock(&model_lock);
	handler(NULL, 40);
	expect(1, HAKIOS_TOUCH_UP, 2, place(7), place(7));
	usleep(50000);
	CHECK(sensing, "not told to sense again");
	a_touch();
}

static bool started_twice(void) { return controller_starts == 2 && sensing; }

static void
falls_silent(void)
{
	comes_up("touchscreen=1");
	send_finger(1, 0, 9, 9, 0);
	expect(0, HAKIOS_TOUCH_DOWN, 0, place(9), place(9));
	pthread_mutex_lock(&model_lock);
	held_low = true;
	pthread_mutex_unlock(&model_lock);
	handler(NULL, 40);
	expect(1, HAKIOS_TOUCH_UP, 0, place(9), place(9));
	usleep(50000);
	CHECK(forgets == 1, "%u", forgets);
	CHECK(within(8000, started_twice), "%u starts", controller_starts);
	usleep(50000);
	a_touch();
}

static void
nobody_there(void)
{
	touch_absent = true;
	boot_args = "touchscreen=1";
	hakios_sec_ts_init();
	CHECK(within(20000, given_up), "%s", log_text);
	CHECK((power[3] & 6) == 0 && gpp5.function == 0x33333333, "off, the pins as found: %02x %x", power[3], gpp5.function);
	hakios_sec_ts_quiesce();
}

static void
no_power_chip(void)
{
	power_absent = true;
	boot_args = "touchscreen=1";
	hakios_sec_ts_init();
	CHECK(within(20000, given_up), "%s", log_text);
	CHECK(gpp1.function == 0x22222222, "%x", gpp1.function);
}

static void
only_looked_at(void)
{
	power[3] = 0x3f;
	boot_args = "touchscreen=-1";
	hakios_sec_ts_init();
	usleep(300000);
	CHECK(strstr(log_text, "the controller answers: id ac37910a01") != NULL, "%s", log_text);
	CHECK(power_writes == 0 && !sensing && gpp5.function == 0x33333333 && gpa1.function == 0xffffffff, "something was changed");
	hakios_sec_ts_quiesce();
	CHECK(power[3] == 0x3f, "%02x", power[3]);
}

static void
cut_off_in_a_transfer(void)
{
	comes_up("touchscreen=1");
	hang_after = 150;
	send_finger(1, 0, 9, 9, 0);
	usleep(100000);
	CHECK(hang_after == -1 && posts == 0, "%d", hang_after);
	hakios_sec_ts_quiesce();
	CHECK((power[3] & ~6) == 0x39 && (power[3] & 6) == 0 && gpp5.function == 0x33333333 && gpp1.function == 0x22222222,
	    "%02x %x %x", power[3], gpp5.function, gpp1.function);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "not_asked_for", not_asked_for }, { "from_cold", from_cold }, { "found_running", found_running },
		{ "many_at_once", many_at_once }, { "no_interrupt_to_be_had", no_interrupt_to_be_had },
		{ "interrupt_never_comes", interrupt_never_comes }, { "holds_the_clock", holds_the_clock },
		{ "starts_again_by_itself", starts_again_by_itself }, { "falls_silent", falls_silent },
		{ "nobody_there", nobody_there }, { "no_power_chip", no_power_chip }, { "only_looked_at", only_looked_at },
		{ "cut_off_in_a_transfer", cut_off_in_a_transfer },
	};

	test_thread = pthread_self();
	fake_delay_divisor = 20;
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "sec_ts_driver_test %s: %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures != 0);
		}
	}
	return argc >= 2;
}
