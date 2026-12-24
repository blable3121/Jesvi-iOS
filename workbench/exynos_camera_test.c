/*
 * The Note20 Ultra's cameras (drivers/board/exynos_camera.c), run as they are against a model of the sensors on their buses, the
 * lenses, the supplies, the clocks, the receiver and the writer that goes round its places in memory: the supplies in their
 * order and at their voltages, a burst of a table in one transfer, the newest whole frame for a reader with the exposure it
 * was taken with, and memory left alone and everything dark again when nobody reads, and at the end of the run.
 */
#include <stdarg.h>
#include <unistd.h>

#include "fakekernel.h"

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/exynos_camera.c"

uint32_t hakios_exynos_bank_busy, hakios_exynos_pins_busy;
uint64_t loader_recording[3];
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#include "i2c_model.h"

static struct hakios_board phone = { .name = "c2s", .soc = "exynos990" };
const struct hakios_board *hakios_board(void) { return &phone; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
boolean_t ml_set_interrupts_enabled(boolean_t enable __unused) { return TRUE; }

/* ---- the sensor and the lens ---- */

static struct bank peric0 = { 0x10430000, 0x22222222, 0xff }, lens_bank = { 0x10730060, 0x22222222, 0xff }, gpp5 = { 0x10730000, 0x22222222, 0xff };
static struct bank gpc0 = { 0x107300a0, 0, 0 }, gpm11 = { 0x15c30160, 0, 0 }, gpm22 = { 0x15c302c0, 0, 0 }, gpm0 = { 0x15c30000, 0, 0 }, gpb0 = { 0x107300e0, 0, 0 };
static struct model {                           /* the front one and the back one; the last three: what it needs before it hears anything */
	uint8_t regs[0x10000], lens[256];
	unsigned at, gave;
	bool good, clock, reset;
} models[2];
#define front                   models[0].regs
#define front_lens              models[0].lens
#define back                    models[1].regs
static unsigned longest;
static bool back_absent;

static volatile unsigned made, made_before;     /* frames, and how many there were as this stream began */
static volatile bool choked;                    /* (its registers held back before a stream's first frame: it makes none) */
static bool sensor_has(unsigned address) { return address == 0x10 && models[0].good && models[0].clock && models[0].reset; }
static bool back_has(unsigned address) { return address == 0x10 && models[1].good && models[1].clock && models[1].reset && !back_absent; }
static bool lens_has(unsigned address) { return address == 0x0c && models[0].good; }
static bool back_lens_has(unsigned address) { return address == 0x0c && models[1].good; }
static void
wrote(struct model *m, const uint8_t *b, unsigned count)
{
	m->at = (unsigned)(b[0] << 8 | b[1]);
	m->gave = 0;
	longest = count > longest ? count : longest;
	for (unsigned i = 2; i < count; i++) {
		if (m->at == 0x0100 && b[i] == 1) {
			made_before = made;
			choked = false;
		} else if (m->at == 0x0104 && b[i] == 1 && m->regs[0x0100] == 1 && made == made_before) {
			choked = true;
		}
		m->regs[(m->at == 0x6f12 ? m->at + (i & 1) : m->at + i - 2) & 0xffff] = b[i];
	}
}
static void sensor_wrote(const uint8_t *b, unsigned count) { wrote(&models[0], b, count); }
static void back_wrote(const uint8_t *b, unsigned count) { wrote(&models[1], b, count); }
static uint8_t sensor_gives(void) { return front[(models[0].at + models[0].gave++) & 0xffff]; }
static uint8_t back_gives(void) { return back[(models[1].at + models[1].gave++) & 0xffff]; }
static void lens_wrote(const uint8_t *b, unsigned count) { CHECK(count == 2, "%u bytes to the lens", count); front_lens[b[0]] = b[1]; }
static void back_lens_wrote(const uint8_t *b, unsigned count) { CHECK(count == 2, "%u bytes to the lens", count); models[1].lens[b[0]] = b[1]; }
static uint8_t lens_gives(void) { return 0; }
static struct chip sensor_chip = { .bank = &peric0, .scl = 2, .sda = 3, .wrote = sensor_wrote, .give = sensor_gives, .has = sensor_has, .was_scl = true, .was_sda = true };
static struct chip lens_chip = { .bank = &lens_bank, .scl = 0, .sda = 1, .wrote = lens_wrote, .give = lens_gives, .has = lens_has, .was_scl = true, .was_sda = true };
static struct chip back_chip = { .bank = &gpp5, .scl = 2, .sda = 3, .wrote = back_wrote, .give = back_gives, .has = back_has, .was_scl = true, .was_sda = true };
static struct chip back_lens = { .bank = &peric0, .scl = 0, .sda = 1, .wrote = back_lens_wrote, .give = lens_gives, .has = back_lens_has, .was_scl = true, .was_sda = true };

/* ---- the supplies' chip and the part's power ---- */

static uint8_t supply[64] = { [0x0d] = 0x08, [0x0e] = 0x50, [0x0f] = 0xc0, [0x22] = 0x10, [0x23] = 0x30, [0x2c] = 0x00, [0x2d] = 0x00 };
static uint8_t supply_found[64];
static char order[512];
static bool powered, refuses_power;
static uint8_t broken_supply;

static void fed(void);
bool hakios_s2mpb02_read(uint8_t reg, uint8_t *v) { *v = supply[reg]; return true; }
bool
hakios_s2mpb02_change(uint8_t reg, uint8_t mask, uint8_t bits)
{
	const uint8_t was_there = supply[reg];

	if (reg == broken_supply) {
		return false;
	}
	supply[reg] = (uint8_t)((supply[reg] & ~mask) | bits);
	if ((supply[reg] & 0x80) != (was_there & 0x80) && reg != 0x0e) {
		const size_t n = strlen(order);

		order[n] = reg == 0x0d ? '2' : reg == 0x2d ? 'v' : reg == 0x2c ? 'a' : reg == 0x23 ? 'i' : reg == 0x22 ? 'd' : reg == 0x24 ? '7' :
		    reg == 0x1e ? '1' : reg == 0x2b ? 'e' : reg == 0x27 ? 't' : '?';
		CHECK(n < sizeof(order) - 2, "%s", order);
	}
	fed();
	return true;
}
static void
fed(void)
{
	models[0].good = (supply[0x0d] & 0xc0) == 0xc0 && supply[0x0e] == 0x90 && supply[0x2d] == 0xd8 && supply[0x2c] == 0xde &&
	    supply[0x23] == 0xb0 && supply[0x22] == 0xa4;
	models[1].good = (supply[0x0d] & 0xc0) == 0xc0 && supply[0x0e] == 0x90 && supply[0x24] == 0xb0 && supply[0x1e] == 0xa4 && supply[0x2b] == 0xec &&
	    supply[0x27] == 0xb0 && gpm0.function == 1 && (gpm0.level & 1) != 0 && gpb0.function == 1u << 24 && (gpb0.level & 0x40) != 0;
}

bool
hakios_exynos_part_on(uint32_t at, uint32_t access)
{
	CHECK(at == 0x1d80 && access == 0x17010204, "%x %x", at, access);
	powered = !refuses_power;
	return powered;
}

/* the second power chip: the PHYs' two supplies, off as the phone has them, 0.85 V in before the 1.8 V and out after it */
static uint32_t phy_low = 0x0c, phy_high = 0x2c;
#define PHYS_FED ((phy_low & 0xc0) == 0xc0 && (phy_high & 0xc0) == 0xc0)
bool
hakios_exynos_power_read(uint32_t reg, uint32_t *value)
{
	CHECK(reg == 0x112e || reg == 0x112f, "%x", reg);
	*value = reg == 0x112e ? phy_low : phy_high;
	return true;
}
bool
hakios_exynos_power_write(uint32_t reg, uint32_t value)
{
	CHECK((reg == 0x112e && (value & 0x3f) == 0x0c) || (reg == 0x112f && (value & 0x3f) == 0x2c), "%x at %x", value, reg);
	*(reg == 0x112e ? &phy_low : &phy_high) = value;
	CHECK((phy_high & 0xc0) == 0 || (phy_low & 0xc0) == 0xc0, "1.8 V without the 0.85 V");
	return true;
}
uint32_t hakios_bus_errors(__unused bool let, uint64_t *was) { if (was != NULL) { *was = 0; } return 0; }

/* ---- the registers ---- */

#define WORDS 0x5000
static uint32_t words[BLOCKS][WORDS / 4];
static pthread_mutex_t registers = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *low_memory;
static void (*rings)(void *context, uint32_t intid);
static bool no_interrupt;
#define W(b, a) words[b][(a) / 4]

bool
hakios_exynos_part_off(uint32_t at)
{
	CHECK(at == 0x1d80 && (W(WRITERS, 0x2000) & 1) == 0 && (W(WRITERS, 0x2090) & 1) == 0 && (W(WRITERS, 0x3000) & 1) == 0 && (W(WRITERS, 0x3090) & 1) == 0, "the power taken from a writer at work");
	powered = false;
	return true;
}

static uint32_t *
word(vm_offset_t a)
{
	static uint32_t other;

	for (unsigned b = 0; b < BLOCKS; b++) {
		if (a >= blocks[b].at && a < blocks[b].at + blocks[b].size) {
			CHECK(b == TOP || b == PMU || powered, "%lx without power", (unsigned long)a);
			CHECK(b != PHYS || PHYS_FED, "%lx: a PHY without its supplies (%x, %x)", (unsigned long)a, phy_low, phy_high);
			return &W(b, a - blocks[b].at);
		}
	}
	other = 0;
	return &other;
}

static uint32_t gpc0_drive;
static struct bank *const plain[] = { &gpc0, &gpm11, &gpm22, &gpm0, &gpb0 };    /* (banks of which only the levels matter) */

uint32_t
hakios_test_rd(vm_offset_t a)
{
	uint32_t v;

	if (a == peric0.at) return peric0.function;
	if (a == peric0.at + 4) return (peric0.level & 0xf0) | (uint32_t)!low(&sensor_chip, 2) << 2 | (uint32_t)sensor_chip.was_sda << 3 |
	    (uint32_t)!low(&back_lens, 0) | (uint32_t)back_lens.was_sda << 1;
	if (a == lens_bank.at) return lens_bank.function;
	if (a == lens_bank.at + 4) return (lens_bank.level & 0xfc) | (uint32_t)!low(&lens_chip, 0) | (uint32_t)lens_chip.was_sda << 1;
	if (a == gpp5.at) return gpp5.function;
	if (a == gpp5.at + 4) return (gpp5.level & 0xf3) | (uint32_t)!low(&back_chip, 2) << 2 | (uint32_t)back_chip.was_sda << 3;
	if (a == gpc0.at + 0xc) return gpc0_drive;
	for (unsigned i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		if (a == plain[i]->at) return plain[i]->function;
		if (a == plain[i]->at + 4) return plain[i]->level;
	}
	pthread_mutex_lock(&registers);
	v = *word(a);
	pthread_mutex_unlock(&registers);
	return v;
}

void
hakios_test_wr(vm_offset_t a, uint32_t v)
{
	if ((a & ~0xful) == peric0.at) {
		CHECK((a & 0xf) <= 4, "gpp0's %lx", (unsigned long)a & 0xf);
		*((a & 4) ? &peric0.level : &peric0.function) = v;
		wires(&sensor_chip);
		wires(&back_lens);
	} else if ((a & ~0xful) == gpp5.at) {
		*((a & 4) ? &gpp5.level : &gpp5.function) = v;
		wires(&back_chip);
	} else if ((a & ~0xful) == lens_bank.at) {
		*((a & 4) ? &lens_bank.level : &lens_bank.function) = v;
		wires(&lens_chip);
	} else if (a == gpc0.at + 0xc) {
		gpc0_drive = v;
	} else if (a >= 0x107300a0 && a < 0x107300f0 && (a & 0xc) <= 4) {
		struct bank *b = (a & ~0xful) == gpc0.at ? &gpc0 : &gpb0;

		*((a & 4) ? &b->level : &b->function) = v;
		models[0].clock = (gpc0.function >> 4 & 0xf) == 2;
		models[1].clock = (gpc0.function & 0xf) == 2;
		if (b == &gpb0) {
			order[strlen(order)] = 'c';
		}
		fed();
	} else if ((a & ~0xffful) == 0x15c30000 && (a & 0xc) <= 4) {
		struct bank *b = (a & ~0xful) == gpm11.at ? &gpm11 : (a & ~0xful) == gpm22.at ? &gpm22 : &gpm0;

		*((a & 4) ? &b->level : &b->function) = v;
		CHECK((a & ~0xful) == b->at, "%lx", (unsigned long)a);
		if (b == &gpm0) {
			order[strlen(order)] = 'p';
			fed();
		}
		for (unsigned k = 0; k < 2; k++) {
			b = k == 0 ? &gpm11 : &gpm22;
			models[k].reset = (b->function & 0xf) == 1 && (b->level & 1);
			CHECK(!models[k].reset || models[k].good, "%u out of reset without its supplies", k);
		}
	} else {
		pthread_mutex_lock(&registers);
		if (a == 0x170c2408 || a == 0x170c3408) {
			*word(a) &= ~v;                         /* the events */
		} else {
			*word(a) = v;
		}
		if (a == 0x17040004 || a == 0x17070004) {
			*word(a) &= ~2u;                        /* the reset is over at once */
		} else if ((a == 0x170c2414 || a == 0x170c3414) && (v & 1) != 0) {
			W(WRITERS, (a & 0x3000) + 0x408) |= EVENT_STOPPED;
			W(WRITERS, (a & 0x3000) + 0x90) &= ~1u;
		}
		pthread_mutex_unlock(&registers);
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid_), __unused void *context)
{
	CHECK((intid == 221 || intid == 222) && !edge, "interrupt %u", intid);
	rings = handler;
	return KERN_SUCCESS;
}

vm_offset_t
io_map(vm_map_offset_t phys, vm_size_t size, unsigned int flags, __unused vm_prot_t prot, bool unmappable)
{
	CHECK(phys == 0xdc000000 && size == 0x4000000 && flags == VM_WIMG_DEFAULT && !unmappable, "%lx", (unsigned long)phys);
	return (vm_offset_t)(low_memory = aligned_alloc(PAGE_SIZE, size));
}

/* the sensor's frames, in at the writer: each whole one is its number over and over; four milliseconds each */
static volatile bool world_ends, no_frames;
static uint16_t lines_of[4096];
static void *
frames_come(__unused void *argument)
{
	unsigned place = 0;

	while (!world_ends) {
		const bool k = models[1].reset && back[0x0100] == 1, sent = models[k].regs[0x0100] == 1 && models[k].reset && models[k].clock && !no_frames && !choked;
		const uint32_t w = k ? 0x3000 : 0x2000, r = k ? RECEIVER4 : RECEIVER1;

		pthread_mutex_lock(&registers);
		if (sent && powered && (W(WRITERS, w) & 1) != 0 && (W(r, 4) & 1) != 0 && (W(SYSTEM, 0x500) & (k ? 4 : 8)) != 0) {
			const uint32_t size = W(r, 0x44), to = W(WRITERS, w + 0x10 + 4 * place);

			if ((W(WRITERS, w) & 2) != 0) {
				W(WRITERS, w) &= ~2u;
				place = 0;
			}
			CHECK((W(TOP, 0x1848) & 0xf) == 0 && (W(TOP, 0x104c) & 3) == (W(TOP, 0x28c) >> 29 & 1 ? 1u : 2u), "a slow bus: every frame dropped");
			CHECK(W(SYSTEM, k ? 0x41c : 0x418) == (k ? 4 : 1) && (W(WRITERS, w + 0x4) & 0x7f) == 7 && W(WRITERS, w + 0xb0) == ~0u, "the writer's settings");
			CHECK(to >= 0xdc000000 && to + (uint64_t)STRIDE(size & 0xffff) * (size >> 16) <= 0xe0000000, "written at %x", to);
			W(WRITERS, w + 0x90) = place << 2 | 1;
			W(WRITERS, w + 0x408) |= EVENT_BEGINS;
			made++;
			lines_of[made & 4095] = (uint16_t)(models[k].regs[0x0202] << 8 | models[k].regs[0x0203]);
			memset(low_memory + (to - 0xdc000000), (int)(made & 0xff), STRIDE(size & 0xffff) * (size >> 16));
			W(WRITERS, w + 0x408) |= EVENT_ENDS;
			place = (place + 1) & 31;
			if ((made & 1) != 0) {                          /* (every other time the next has begun before anybody looks) */
				W(WRITERS, w + 0x90) = place << 2 | 1;
			} else {
				W(WRITERS, w + 0x408) &= ~EVENT_BEGINS;
			}
			pthread_mutex_unlock(&registers);
			if (rings != NULL && !no_interrupt && W(WRITERS, w + 0x404) == EVENTS) {
				rings(NULL, 221 + k);
			}
		} else {
			pthread_mutex_unlock(&registers);
		}
		usleep(4000);
	}
	return NULL;
}

/* ---- the tables ---- */

static uint8_t files[2][8192], *file = files[0];
static unsigned file_bytes;
static bool no_file;
static void add(const void *p, unsigned n) { if (n != 0) { memcpy(file + file_bytes, p, n); file_bytes += n; } }
static void
block_of(const char *name, const struct ctab_entry *e, uint32_t n)
{
	char full[8] = "";

	strncpy(full, name, 7);
	add(full, 8);
	add(&n, 4);
	add(e, n * sizeof(*e));
}
static void
make_file(bool is_back)
{
	const struct ctab_head h = { .magic = "RWCTAB02", .slave = 0x20, .address_bytes = 2, .data_bytes = 2, .id = is_back ? 0 : 0x30a1, .id_mask = is_back ? 0 : 0xffff, .modes = 2 };
	const struct ctab_mode backs[2] = {
		{ .width = 1984, .height = 1488, .lanes = 3, .cphy = 1, .settle = 7, .pixel_clock = 1918220000, .line_length = 6656, .frame_length = 9606, .data_type = 0x2b },
		{ .width = 4000, .height = 3000, .lanes = 3, .cphy = 1, .settle = 7, .pixel_clock = 1918220000, .line_length = 19968, .frame_length = 3200, .data_type = 0x2b },
	};
	const struct ctab_mode m[2] = {
		{ .width = 1824, .height = 1368, .lanes = 4, .settle = 9, .pixel_clock = 806000000, .line_length = 18752, .frame_length = 1431, .data_type = 0x2b },
		{ .width = 3648, .height = 2736, .lanes = 4, .settle = 9, .pixel_clock = 807720000, .line_length = 9384, .frame_length = 2864, .data_type = 0x2b },
	};
	struct ctab_entry init[70] = { { 0x6010, 1, 2, 2, 0, 0, 3000 } }, one = { 0x0344, 0x1234, 2, 2, 0, 0, 0 }, byte = { 0x0136, 0x1a, 2, 1, 0, 0, 0 };
	const uint32_t tables = 5;

	for (unsigned i = 1; i < 21; i++) {
		init[i] = (struct ctab_entry){ 0x6f12, (uint16_t)(0x100 + i), 2, 2, CTAB_BURST, 0, 0 };
	}
	file = files[is_back];
	file_bytes = 0;
	add(&h, sizeof(h));
	add(is_back ? backs : m, sizeof(m));
	block_of("pwrup", NULL, 0);
	block_of("pwrdn", NULL, 0);
	add(&tables, 4);
	block_of("init", init, 21);
	block_of("res0", &one, 1);
	block_of("link0", &byte, 1);
	block_of("res1", &one, 1);
	block_of("link1", &byte, 1);
}
const uint8_t *
hakios_image_file(const char *dir, const char *name, uint64_t *size, __unused int *disk)
{
	const bool is_back = strcmp(name, "camera-s5khm1.tab") == 0;

	/* (the wide and the zoom one are not modelled here: a small image without their tables) */
	if (strcmp(name, "camera-s5k2l3.tab") == 0 || strcmp(name, "camera-s5k3m5.tab") == 0) {
		return NULL;
	}
	CHECK(strcmp(dir, "fw") == 0 && (is_back || strcmp(name, "camera-s5k3j1.tab") == 0), "%s/%s", dir, name);
	*size = file_bytes;
	return no_file ? NULL : files[is_back];
}

/* ---- */

/* (a pin is written more than once, for its function and its level: those are one) */
static bool
in_order(void)
{
	char once[sizeof(order)] = "";

	for (unsigned i = 0, n = 0; order[i] != 0; i++) {
		if (n == 0 || once[n - 1] != order[i] || (order[i] != 'p' && order[i] != 'c')) {
			once[n++] = order[i];
		}
	}
	return strcmp(once, "27p1cettec1p72" "2vaiddiav2") == 0;
}

static uint8_t *picture;
static struct hakios_camera_frame *got;
static int
frame(void)
{
	return fake_dev_read("hakios-camera", picture, sizeof(*got) + 1984u * 10 / 8 * 1488 + 65536);
}
static bool at_the_end;                         /* (the power chip is not asked on the run's way out: the PHYs' supplies stay) */
static bool dark(void) { return !powered && (at_the_end || (phy_low == 0x0c && phy_high == 0x2c)) && !models[0].reset && !models[0].clock && !models[1].reset && !models[1].clock && !models[1].good && (gpm0.level & 1) == 0 && (gpb0.level & 0x40) == 0 && (supply[0x24] & 0x80) == 0 && (supply[0x2b] & 0x80) == 0 && (supply[0x0d] & 0xc0) == 0 && ((supply[0x22] | supply[0x23] | supply[0x2c] | supply[0x2d]) & 0x80) == 0; }
static bool
until_dark(void)
{
	for (unsigned i = 0; i < 4000 && !dark(); i++) {
		usleep(1000);
	}
	return dark();
}
static bool
until_device(void)
{
	for (unsigned i = 0; i < 4000; i++) {
		if (fake_dev_open("hakios-camera", 0) == 0) {
			return true;
		}
		usleep(1000);
	}
	return false;
}

int
main(int argc, char **argv)
{
	pthread_t world;
	const char *what = argc < 2 ? "" : argv[1];

	if (argc < 2) {
		printf("frames\nback\nback_full_size\nno_back\nexposure\nno_interrupt\nfull_size\npicture\nno_sensor\nbad_supply\nno_frames\nno_tables\nthe_end\nother_phone\n");
		return 0;
	}
	alarm(60);
	memcpy(supply_found, supply, sizeof(supply));
	front[0] = 0x30;
	front[1] = 0xa1;
	back[0] = 0x1a;
	back[1] = 0xd1;
	back_absent = strcmp(what, "no_back") == 0 || strcmp(what, "no_sensor") == 0 || strcmp(what, "bad_supply") == 0;
	W(MMU0, 0x34) = W(MMU1, 0x34) = 0x7u << 28;
	W(TOP, 0x28c) = strcmp(what, "no_interrupt") == 0 ? 0 : 1u << 29;      /* (one of them with that PLL off) */
	W(TOP, 0x2020) = W(TOP, 0x201c) = 0x100004;
	W(TOP, 0x3008) = W(TOP, 0x3004) = 0x100005;
	W(TOP, 0x104c) = W(TOP, 0x101c) = W(TOP, 0x1818) = W(TOP, 0x1018) = W(TOP, 0x1814) = 0x200;
	W(TOP, 0x1848) = 0x205;
	picture = malloc(sizeof(*got) + 5008 * 3000 + 65536);
	got = (struct hakios_camera_frame *)picture;
	make_file(true);
	make_file(false);
	boot_args = "cam=5 lowdma=0xd8000000";
	no_interrupt = strcmp(what, "no_interrupt") == 0;
	no_frames = strcmp(what, "no_frames") == 0;
	no_file = strcmp(what, "no_tables") == 0;
	broken_supply = strcmp(what, "bad_supply") == 0 ? 0x2c : 0xff;
	if (strcmp(what, "no_sensor") == 0) {
		front[1] = 0xa2;
	} else if (strcmp(what, "other_phone") == 0) {
		phone.name = "x1s";
	} else if (strcmp(what, "full_size") == 0 || strcmp(what, "back_full_size") == 0) {
		boot_args = "cam=5 lowdma=0xd8000000 cam_mode=1";
	} else if (strcmp(what, "back") == 0) {
		boot_args = "cam=5 lowdma=0xd8000000 cam_mode=0";
	}
	pthread_create(&world, NULL, frames_come, NULL);
	hakios_exynos_camera_init();
	if (strcmp(what, "no_sensor") == 0 || strcmp(what, "bad_supply") == 0 || no_file || strcmp(what, "other_phone") == 0) {
		usleep(300000);
		CHECK(fake_dev_open("hakios-camera", 0) != 0, "a camera that is not there");
		CHECK(dark(), "left on");
		CHECK(W(TOP, 0x104c) == 0x200 && W(TOP, 0x3008) == 0x100005, "the clocks not as found: %x %x", W(TOP, 0x104c), W(TOP, 0x3008));
		goto out;
	}
	CHECK(until_device(), "no device");
	CHECK(until_dark() && in_order(), "the supplies' order: %s", order);
	if (no_frames) {
		int error = EAGAIN;

		for (unsigned i = 0; i < 4 && error == EAGAIN; i++) {
			error = frame();                /* (each try of the driver's lasts two seconds) */
		}
		CHECK(error == EIO, "%d", error);
		CHECK(broken && until_dark(), "still tried");
		CHECK(frame() == EIO, "no error");
		goto out;
	}
	if (strcmp(what, "full_size") == 0) {
		CHECK(frame() == 0 && got->width == 3648 && got->height == 2736 && got->stride == 4560 && got->line_ns == 11617, "%ux%u %u %u", got->width,
		    got->height, got->stride, got->line_ns);
		CHECK(fake_dev_write("hakios-camera", &(struct hakios_camera_command){ .command = HAKIOS_CAMERA_SENSOR, .b = 0 }, sizeof(struct hakios_camera_command)) == 0, "no change");
		for (unsigned i = 0; i < 200 && got->width != 1824; i++) {
			CHECK(frame() == 0, "no frame");
		}
		CHECK(got->width == 1824, "the mode stays");
	}
	if (strcmp(what, "back_full_size") == 0) {
		goto the_back;
	}
	CHECK(frame() == 0, "no frame");
	CHECK(memcmp(got->magic, HAKIOS_CAMERA_MAGIC, 8) == 0 && got->header_bytes == sizeof(*got) && got->width == 1824 && got->height == 1368 &&
	    got->stride == 2288 && got->format == 1 && got->bayer == 1 && got->line_ns == 23265 && got->frame_lines_min == 1431, "the head");
	CHECK(got->sensor == 0 && got->darwin_back == !back_absent && got->darwin_front == 0 && strcmp(got->chip, "S5K3J1") == 0, "whose camera");
	CHECK(front[0x6010] == 0 && front[0x6011] == 1 && front[0x6f12] == 1 && front[0x6f13] == 20 && front[0x0136] == 0x1a, "the tables");
	CHECK(longest == 42, "a burst of 20 words in transfers of %u bytes", longest);
	CHECK((W(RECEIVER1, 4) >> 8 & 3) == 3 && W(RECEIVER1, 0x44) == (1368u << 16 | 1824) && W(PHYS, 0x2b00 + 0x134) == 3, "the receiver");
	for (unsigned i = 0, before = 0; i < 60; i++) {
		const uint8_t *p = picture + sizeof(*got);

		CHECK(frame() == 0, "no frame");
		CHECK(got->sequence > before, "frame %llu after %u", (unsigned long long)got->sequence, before);
		before = (unsigned)got->sequence;
		/* (it was whole when it was given out, and nothing has written on it since) */
		CHECK(p[0] == p[got->stride * got->height - 1] && p[0] == p[got->stride * 700], "a torn frame: %u %u", p[0], p[got->stride * got->height - 1]);
		CHECK((uint8_t)(made - p[0]) <= 3, "an old frame: %u of %u", p[0], made & 0xff);
	}
	if (strcmp(what, "exposure") == 0) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_EXPOSURE, .a = 5000, .b = 0x9999 };
		unsigned i;

		CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
		for (i = 0; i < 50 && got->exposure_lines != 5000; i++) {
			CHECK(frame() == 0, "no frame");
		}
		CHECK(got->exposure_lines == 5000 && got->gain == 0x200 && got->frame_lines == 5008, "%u lines, %x, %u", got->exposure_lines, got->gain, got->frame_lines);
		CHECK(front[0x0104] == 0 && front[0x0202] == 5000 >> 8 && front[0x0340] == 5008 >> 8 && front[0x0204] == 2, "the sensor's");
		c.a = 100000;
		CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
		for (i = 0; i < 50 && got->exposure_lines == 5000; i++) {
			CHECK(frame() == 0, "no frame");
		}
		CHECK(got->exposure_lines == 1431 * 4 - 8 && got->frame_lines == 1431 * 4, "%u of %u", got->exposure_lines, got->frame_lines);
		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_FOCUS, .a = 1023 };
		CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
		for (i = 0; i < 50 && got->focus != 1023; i++) {
			CHECK(frame() == 0, "no frame");
		}
		CHECK(got->focus == 1023 && front_lens[0] == 0xff && front_lens[1] == 0x80 && front_lens[2] == 0, "the lens %x %x", front_lens[0], front_lens[1]);
		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_SENSOR, .a = 9, .b = ~0u };
		CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == EINVAL, "a sensor nobody has");
	} else if (strcmp(what, "no_back") == 0) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = 1, .b = ~0u };

		CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == EINVAL, "a back camera that is not there");
	} else if (strncmp(what, "back", 4) == 0) {
the_back:;
		const bool full = strcmp(what, "back_full_size") == 0;

		for (unsigned turn = 0; turn < 4; turn++) {
			const uint32_t k = !(turn & 1);
			struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = k, .b = ~0u };
			unsigned i;

			CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
			for (i = 0; i < 200 && (got->sensor != k || i == 0); i++) {
				CHECK(frame() == 0, "no frame");
				if (got->sensor != k) {
					CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
				}
			}
			CHECK(got->sensor == k && got->sequence <= 200, "still camera %u's frames", got->sensor);
			if (k == 0) {
				CHECK(strcmp(got->chip, "S5K3J1") == 0 && got->gain_max == 0x200 && got->width == (full ? 3648 : 1824), "%s %u", got->chip, got->width);
				continue;
			}
			CHECK(strcmp(got->chip, "S5KHM1") == 0 && got->gain_max == 0x600 && got->width == (full ? 4000 : 1984) && got->height == (full ? 3000 : 1488) &&
			    got->stride == (full ? 5008 : 2480) && got->exposure_lines == got->frame_lines_min / 2 && got->focus == 500, "%s %ux%u %u, %u lines, %u", got->chip,
			    got->width, got->height, got->stride, got->exposure_lines, got->focus);
			CHECK((W(RECEIVER4, 4) & (7u << 13 | 3u << 10 | 3u << 8 | 1u << 21)) == (2u << 10 | 2u << 8 | 1u << 21) && (W(PHYS, 0x2400 + 0x30) & 0x1ff) == 7 &&
			    (W(PHYS, 0x2600) & 1) == 1 && W(PHYS, 0x1010) == 0x40 && W(PHYS, 0x2300) == 0, "the receiver %x", W(RECEIVER4, 4));
			CHECK(back[0x0136] == 0x1a && back[0x020e] == 1 && back[0x6f13] == 20, "the tables");
			for (i = 0; i < 20 && !full; i++) {
				const uint8_t *p = picture + sizeof(*got);

				CHECK(frame() == 0 && got->sensor == 1, "no frame");
				CHECK(p[0] == p[got->stride * got->height - 1] && p[0] == p[got->stride * 700], "a torn frame");
			}
			c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_FOCUS, .a = 1023 };
			CHECK(fake_dev_write("hakios-camera", &c, sizeof(c)) == 0, "refused");
			for (i = 0; i < 50 && got->focus != 1023; i++) {
				CHECK(frame() == 0, "no frame");
			}
			CHECK(got->focus == 1023 && models[1].lens[0] == 0xff, "its lens");
		}
	} else if (strcmp(what, "picture") == 0) {
		struct { struct hakios_camera_command c; uint8_t p[4000]; } w = { .c = { .command = HAKIOS_CAMERA_KEEP, .a = 40, .b = 25, .c = 160, .d = 3, .bytes = 4000 } };

		memset(w.p, 0x5a, sizeof(w.p));
		CHECK(fake_dev_write("hakios-camera", &w, sizeof(w)) == 0, "refused");
		CHECK(loader_recording[0] + loader_recording[1] == 0xe0000000 && loader_recording[1] == 16384, "%llx %llx", (unsigned long long)loader_recording[0],
		    (unsigned long long)loader_recording[1]);
		CHECK(memcmp((void *)loader_recording[2], "RWCAM001", 8) == 0 && ((uint8_t *)loader_recording[2])[4096 + 3999] == 0x5a, "the picture");
		w.c.bytes = 40000000;
		w.c.c = 1600000;
		CHECK(fake_dev_write("hakios-camera", &w, sizeof(w)) == ENOSPC, "one with no room for it");
	} else if (strcmp(what, "the_end") == 0) {
		at_the_end = true;
		hakios_exynos_camera_quiesce();
		CHECK(dark(), "left on");
		CHECK((W(WRITERS, 0x2000) & 1) == 0, "still writing");
		_exit(failures != 0 ? 1 : (printf("the_end ok\n"), fflush(stdout), 0));
	}
	CHECK(until_dark(), "on, and nobody reads");
	CHECK(front_lens[2] == 0x20, "the lens left up");
	CHECK(W(TOP, 0x104c) == 0x200 && W(TOP, 0x3008) == 0x100005, "the clocks not as found: %x %x", W(TOP, 0x104c), W(TOP, 0x3008));
	CHECK(peric0.function == (strncmp(what, "back", 4) == 0 ? 0x22220000u : 0x22220022u), "the bus's pins: %x", peric0.function);
	usleep(20000);
	CHECK(frame() == 0, "no second time");
out:
	world_ends = true;
	pthread_join(world, NULL);
	if (failures == 0) {
		printf("%s ok\n", what);
	}
	fflush(stdout);
	_exit(failures != 0);
}
