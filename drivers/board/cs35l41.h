/*
 * Cirrus Logic's CS35L41: an amplifier for one small speaker with the converter that makes its supply, told what to do
 * over I2C -- registers of 32 bits at addresses of 32 bits, the high byte first -- and fed by a serial sound bus whose
 * clock is also what it runs on. How it is set up is Cirrus' driver's (cs35l41.c, facts, no code), as first written down
 * for the iOS 16 port of these phones (redwood_exynos_sound.c, APSL-2.0: NOTICE.md).
 *
 *   l41_prepare()   after its reset: that it is one, its trims from its fuses into the registers they are for, the bus's
 *                   format; muted, powered down
 *   l41_up()        powered up: only while the bus's clock runs
 *   l41_level()     how far under its loudest, in eighths of a dB
 *   l41_down()      muted, powered down
 *   l41_faults()    what it has reported: a short, too hot, a supply out of bounds
 *
 * The file that includes this one has rd() and wr() and the pins (I2C_GPIO_OWN_PINS, board/exynos_pins.h), and holds the
 * bus while it calls (l41_bus: the two lines).
 */
#ifndef HAKIOS_CS35L41_H
#define HAKIOS_CS35L41_H

#include "exynos_pins.h"
#include "log.h"
#include "time.h"

struct cs35l41 {
	const char *name;
	uint8_t address;
	unsigned reset;                         /* the pin that lets it out of its reset when high */
	uint32_t slot;                          /* which of the stream's channels it plays */
	bool ready;
	uint32_t level;                         /* what its volume was given last */
};

#define L41_ID                  0x00000000u
#define L41_REVISION            0x00000004u
#define L41_FUSES_KIND          0x00000010u
#define L41_KEY                 0x00000040u
#define L41_FUSES               0x00000400u
#define L41_POWER               0x00002014u     /* bit 0: up */
#define L41_POWER_PATCH         0x00002084u
#define L41_CLOCK_FROM          0x00002c04u     /* the PLL: from what (2-0), in use (4), what rate (10-5), open (11) */
#define L41_RATE                0x00002c0cu
#define L41_BOOST_CURRENT       0x00003808u
#define L41_BUS_ON              0x00004800u
#define L41_BUS_CLOCK           0x00004804u
#define L41_BUS_FORMAT          0x00004808u
#define L41_BUS_IDLE            0x0000480cu
#define L41_BUS_SLOTS           0x00004820u
#define L41_BUS_BITS            0x00004840u
#define L41_PLAYS               0x00004c00u
#define L41_VOLUME              0x00006000u     /* bits 13-3: eighths of a dB, two's complement */
#define L41_SAYS                0x00010010u
#define L41_SAYS_4              0x0001001cu
#define L41_SAYS_NOT            0x00010110u

#define L41_IS                  0x35a40u
#define L41_IS_R                0x35b40u        /* (its odd revisions) */
#define L41_FUSES_READ          0x02u
#define L41_IS_UP               0x01000000u
#define L41_IS_DOWN             0x00800000u
#define L41_WRONG               0x800281c0u
#define L41_MUTED               0x400u
#define L41_LEAST               816u            /* eighths of a dB: past this it is muted */
#define L41_CLOCK_6144          0x28u           /* the bus's clock, by its number: 48 kHz, four slots of 32 bits */

static struct i2c_gpio l41_bus;

static bool
l41_send(uint32_t reg, const struct cs35l41 *a)
{
	bool ok = i2c_gpio_write(&l41_bus, (uint8_t)(a->address << 1));

	for (int shift = 24; ok && shift >= 0; shift -= 8) {
		ok = i2c_gpio_write(&l41_bus, (uint8_t)(reg >> shift));
	}
	return ok;
}

static bool
l41_take(void)
{
	unsigned clocks;

	return i2c_gpio_take(&l41_bus) || i2c_gpio_unwedge(&l41_bus, &clocks);
}

static bool
l41_write(const struct cs35l41 *a, uint32_t reg, uint32_t value)
{
	bool ok;

	if (!l41_take()) {
		return false;
	}
	i2c_gpio_start(&l41_bus);
	ok = l41_send(reg, a);
	for (int shift = 24; ok && shift >= 0; shift -= 8) {
		ok = i2c_gpio_write(&l41_bus, (uint8_t)(value >> shift));
	}
	i2c_gpio_stop(&l41_bus);
	i2c_gpio_give_back(&l41_bus);
	return ok;
}

static bool
l41_read(const struct cs35l41 *a, uint32_t reg, uint32_t *value)
{
	uint32_t v = 0;
	bool ok;

	if (!l41_take()) {
		return false;
	}
	i2c_gpio_start(&l41_bus);
	ok = l41_send(reg, a);
	if (ok) {
		i2c_gpio_start(&l41_bus);
		ok = i2c_gpio_write(&l41_bus, (uint8_t)(a->address << 1 | 1));
	}
	for (unsigned i = 0; ok && i < 4; i++) {
		v = v << 8 | i2c_gpio_read(&l41_bus, i < 3);
	}
	i2c_gpio_stop(&l41_bus);
	i2c_gpio_give_back(&l41_bus);
	*value = v;
	return ok;
}

static bool
l41_change(const struct cs35l41 *a, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t was;

	return l41_read(a, reg, &was) && l41_write(a, reg, (was & ~mask) | (value & mask));
}

/* (some registers are written only between two words, and not after two others) */
static bool
l41_key(const struct cs35l41 *a, uint32_t first, uint32_t second)
{
	return l41_write(a, L41_KEY, first) && l41_write(a, L41_KEY, second);
}

/*
 * Its trims: 32 words of fuses, in which 99 values of so many bits each follow one another from bit 16 of the third word
 * on, and which register and which bits of it each is for. Kind 1 of the fuses has not the 94th.
 */
#define L41_TRIMS               99
#define L41_TRIM_NOT_IN_1       93

static bool
l41_trim(const struct cs35l41 *a)
{
	static const struct { uint32_t reg; uint8_t shift, bits; } trims[L41_TRIMS] = {
		{ 0x02030, 0, 4 }, { 0x02030, 7, 1 }, { 0x0208c, 24, 6 }, { 0x02090, 14, 4 }, { 0x02090, 10, 4 }, { 0x0300c, 11, 4 },
		{ 0x0394c, 23, 2 }, { 0x03950, 0, 7 }, { 0x03950, 8, 7 }, { 0x03950, 16, 8 }, { 0x03950, 24, 8 }, { 0x03954, 0, 7 },
		{ 0x03954, 8, 7 }, { 0x03954, 16, 8 }, { 0x03954, 24, 8 }, { 0x03958, 0, 7 }, { 0x03958, 8, 7 }, { 0x03958, 16, 8 },
		{ 0x03958, 24, 8 }, { 0x0395c, 0, 7 }, { 0x0395c, 8, 7 }, { 0x0395c, 16, 8 }, { 0x0395c, 24, 8 }, { 0x0416c, 0, 8 },
		{ 0x04160, 0, 7 }, { 0x0416c, 8, 8 }, { 0x04160, 16, 10 }, { 0x0416c, 16, 12 }, { 0x0416c, 28, 1 }, { 0x04170, 0, 6 },
		{ 0x04170, 6, 1 }, { 0x04170, 8, 6 }, { 0x04170, 14, 1 }, { 0x04170, 16, 9 }, { 0x04360, 0, 5 }, { 0x04360, 6, 9 },
		{ 0x04448, 0, 8 }, { 0x04448, 8, 8 }, { 0x04448, 16, 8 }, { 0x04448, 24, 8 }, { 0x0444c, 0, 3 }, { 0x06e30, 0, 5 },
		{ 0x06e30, 8, 5 }, { 0x06e30, 16, 5 }, { 0x06e30, 24, 5 }, { 0x06e34, 0, 5 }, { 0x06e34, 8, 5 }, { 0x06e34, 16, 5 },
		{ 0x06e34, 24, 5 }, { 0x06e38, 0, 5 }, { 0x06e38, 8, 5 }, { 0x06e38, 16, 5 }, { 0x06e38, 24, 5 }, { 0x06e3c, 0, 5 },
		{ 0x06e3c, 8, 5 }, { 0x06e3c, 16, 5 }, { 0x06e3c, 24, 5 }, { 0x06e40, 0, 5 }, { 0x06e40, 8, 5 }, { 0x06e40, 16, 5 },
		{ 0x06e40, 24, 5 }, { 0x06e44, 0, 5 }, { 0x06e48, 0, 10 }, { 0x06e48, 10, 10 }, { 0x06e48, 20, 10 }, { 0x06e4c, 0, 10 },
		{ 0x06e4c, 10, 10 }, { 0x06e4c, 20, 10 }, { 0x06e50, 0, 10 }, { 0x06e50, 10, 10 }, { 0x06e50, 20, 10 }, { 0x06e54, 0, 10 },
		{ 0x06e54, 10, 10 }, { 0x06e54, 20, 10 }, { 0x06e58, 0, 10 }, { 0x06e58, 10, 10 }, { 0x06e58, 20, 10 }, { 0x06e5c, 0, 10 },
		{ 0x06e5c, 10, 10 }, { 0x06e5c, 20, 10 }, { 0x06e60, 0, 10 }, { 0x06e60, 10, 10 }, { 0x06e60, 20, 10 }, { 0x06e64, 0, 10 },
		{ 0x07418, 7, 5 }, { 0x0741c, 0, 5 }, { 0x0741c, 11, 4 }, { 0x0741c, 19, 4 }, { 0x07434, 17, 1 }, { 0x07434, 18, 7 },
		{ 0x07068, 0, 9 }, { 0x0410c, 7, 1 }, { 0x0400c, 0, 7 }, { 0x04000, 11, 1 }, { 0x17040, 0, 8 }, { 0x17040, 8, 8 },
		{ 0x17040, 16, 8 }, { 0x17040, 24, 8 }, { 0x17044, 0, 24 },
	};
	uint32_t fuses[33] = { 0 }, kind = 0, at = 2 * 32 + 16;
	bool ok = l41_key(a, 0x5555, 0xaaaa) && l41_read(a, L41_FUSES_KIND, &kind);

	for (unsigned i = 0; ok && i < 32; i++) {
		ok = l41_read(a, L41_FUSES + 4 * i, &fuses[i]);
	}
	kind &= 0xf;
	if (ok && ((fuses[1] & 0xfffffffe) != 0x1500 || (fuses[2] & 0xffff) != 0x300 || kind < 1 || kind > 3)) {
		hakios_say("sound: the %s's fuses begin %#x %#x, kind %u: not as this driver knows them\n", a->name, fuses[1], fuses[2], kind);
		ok = false;
	}
	for (unsigned i = 0; ok && i < L41_TRIMS; at += trims[i].bits, i++) {
		const uint32_t mask = (1u << trims[i].bits) - 1;
		const uint64_t two = fuses[at / 32] | (uint64_t)fuses[at / 32 + 1] << 32;

		if (kind != 1 || i != L41_TRIM_NOT_IN_1) {
			ok = l41_change(a, trims[i].reg, mask << trims[i].shift, ((uint32_t)(two >> at % 32) & mask) << trims[i].shift);
		}
	}
	return l41_key(a, 0xcccc, 0x3333) && ok;
}

/* PEAK_MA: the most the converter may take, as the board says */
static bool
l41_prepare(struct cs35l41 *a, uint32_t peak_ma)
{
	const struct { uint32_t reg, mask, value; } setup[] = {
		{ L41_BUS_IDLE, 0x3, 0x3 },                             /* its own data line let go when it is not its turn */
		{ L41_BOOST_CURRENT, 0x7f, (peak_ma - 1600) / 50 + 0x10 },
		{ L41_BUS_FORMAT, 0xff000755, 32u << 24 },              /* it follows the clock; slots of 32 bits, the first bit a clock late */
		{ L41_BUS_BITS, 0x3f, 24 },
		{ L41_BUS_SLOTS, 0x3f3f, a->slot | (a->slot ^ 1) << 8 },
		{ L41_RATE, 0x1f, 3 },                                  /* 48 kHz */
		{ L41_BUS_CLOCK, 0x3f, L41_CLOCK_6144 },
		{ L41_CLOCK_FROM, 0x0800, 0x0800 },
		{ L41_CLOCK_FROM, 0x07e0, L41_CLOCK_6144 << 5 },
		{ L41_CLOCK_FROM, 0x0010, 0 },
		{ L41_CLOCK_FROM, 0x0007, 0 },                          /* from the bus's clock */
		{ L41_CLOCK_FROM, 0x0800, 0 },
		{ L41_CLOCK_FROM, 0x0010, 0x0010 },
		{ L41_PLAYS, ~0u, 0x08 },                               /* what comes over the bus */
		{ L41_VOLUME, 0x7ff << 3, L41_MUTED << 3 },
		{ L41_BUS_ON, 1u << 16, 1u << 16 },
	};
	uint32_t id = 0, revision = 0, says = 0;
	bool ok;

	a->ready = false;
	a->level = L41_MUTED;
	if (!l41_read(a, L41_ID, &id) || !l41_read(a, L41_REVISION, &revision)) {
		hakios_say("sound: the %s (%#x) does not answer\n", a->name, a->address);
		return false;
	}
	if (id != ((revision & 1) != 0 ? L41_IS_R : L41_IS)) {
		hakios_say("sound: the %s is a %#x, revision %#x: not a CS35L41\n", a->name, id, revision);
		return false;
	}
	ok = l41_write(a, L41_SAYS_NOT, 0x7ffcfe3f);
	if (revision == 0xa0) {
		static const uint32_t patch[][2] = { { 0x3854, 0x05180240 }, { 0x7418, 0x9091a1c8 }, { 0x3014, 0x0200ee0e },
			                             { 0x381c, 0x51 }, { 0x54, 4 }, { 0x10318, 0 }, { 0x10b18, 0 } };

		ok = ok && l41_key(a, 0x5555, 0xaaaa);
		for (unsigned i = 0; ok && i < sizeof(patch) / sizeof(patch[0]); i++) {
			ok = l41_write(a, patch[i][0], patch[i][1]);
		}
		ok = l41_key(a, 0xcccc, 0x3333) && ok;
	}
	for (unsigned waited = 0; ok && waited < 100 && !(l41_read(a, L41_SAYS_4, &says) && (says & L41_FUSES_READ)); waited++) {
		sleep_ms(1);
	}
	if (!ok || (says & L41_FUSES_READ) == 0) {
		hakios_say("sound: the %s has not read its fuses (%#x)\n", a->name, says);
		return false;
	}
	ok = l41_trim(a);
	for (unsigned i = 0; ok && i < sizeof(setup) / sizeof(setup[0]); i++) {
		ok = l41_change(a, setup[i].reg, setup[i].mask, setup[i].value);
	}
	hakios_say("sound: the %s (%#x), a CS35L41 of revision %#x: %s\n", a->name, a->address, revision, ok ? "ready" : "NOT set up");
	return a->ready = ok;
}

static uint32_t
l41_faults(const struct cs35l41 *a)
{
	uint32_t says = ~0u;

	return !a->ready ? 0 : l41_read(a, L41_SAYS, &says) ? says & L41_WRONG : ~0u;    /* (one that does not answer is not well either) */
}

static void
l41_level(struct cs35l41 *a, uint32_t below)
{
	const uint32_t level = below >= L41_LEAST ? L41_MUTED : -below & 0x7ff;

	if (a->ready && level != a->level && l41_change(a, L41_VOLUME, 0x7ff << 3, level << 3)) {
		a->level = level;
	}
}

/* (the two words of the key, and a register its maker has written before it is powered and after) */
static bool
l41_power(struct cs35l41 *a, bool up)
{
	const uint32_t patch = up ? 0x002f1aa0 : 0x002f1aa3, done = up ? L41_IS_UP : L41_IS_DOWN;
	uint32_t says = 0;
	bool ok = true;

	if (up) {
		ok = l41_key(a, 0x55, 0xaa) && l41_write(a, L41_POWER_PATCH, patch) && l41_key(a, 0xcc, 0x33);
	}
	ok = l41_change(a, L41_POWER, 1, up) && ok;
	for (unsigned waited = 0; waited < 20 && !(l41_read(a, L41_SAYS, &says) && (says & (done | L41_WRONG))); waited++) {
		sleep_ms(1);
	}
	(void)l41_write(a, L41_SAYS, done);
	if (!up) {
		ok = l41_key(a, 0x55, 0xaa) && l41_write(a, L41_POWER_PATCH, patch) && l41_key(a, 0xcc, 0x33) && ok;
	}
	if (!ok || (says & done) == 0 || (up && (says & L41_WRONG))) {
		hakios_say("sound: the %s does not power %s (%#x)\n", a->name, up ? "up" : "down", says);
		return false;
	}
	return true;
}

static bool
l41_up(struct cs35l41 *a)
{
	return !a->ready || l41_power(a, true);
}

static void
l41_down(struct cs35l41 *a)
{
	if (a->ready) {
		l41_level(a, L41_LEAST);
		(void)l41_power(a, false);
	}
}

#endif /* HAKIOS_CS35L41_H */
