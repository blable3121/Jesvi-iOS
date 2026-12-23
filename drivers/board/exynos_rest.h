/*
 * What an Exynos 990 needs to be told once for its clocks to stand still by themselves while nobody uses them. It comes
 * up with most of that off, S-Boot leaves it so, and Samsung's kernel switches it on as it starts (pmucal_lpm_init[],
 * cal-if/exynos9830/flexpmu_cal_system_exynos9830.h: addresses and values, facts; no code). Without it a phone that does
 * nothing at all, its screen off, drew 480 to 600 mA from its battery; Samsung's own kernel draws 60.
 *
 * Boot-arg rests=MASK: only those kinds (a bit each, as in enum rest_kind); 0: none.
 */
#ifndef HAKIOS_EXYNOS_REST_H
#define HAKIOS_EXYNOS_REST_H

enum rest_kind {
	REST_BUS,               /* a part's buses, and its memories' clock: gated while nothing passes */
	REST_CONTROLLER,        /* a clock controller's own clock, and its crystal's: only while it has something to do */
	REST_SHORT_STOP,        /* a cluster's, the memory's: stopped in the middle of what it does when nobody waits */
	REST_STEPS,             /* how a cluster comes back from that: in steps, for the current's sake */
	REST_PICTURES,          /* the display controller's channels, each for itself */
	REST_REQUESTS,          /* blocks nobody drives that ask for a clock */
	REST_STORAGE,
	REST_KINDS
};

struct rest { uint32_t at, mask, value; uint8_t kind; };

/* the system registers' pages of the parts: +0x104 a bit a bus, +0x108 bit 0: the memories' clock always on */
static const uint32_t rest_buses[] = {
	0x15820000, 0x18c10000, 0x1a320000, 0x1a420000, 0x15c20000, 0x1a020000, 0x1d000000, 0x1d100000, 0x17020000, 0x19620000,
	0x17520000, 0x19020000, 0x19820000, 0x19920000, 0x19a20000, 0x18a20000, 0x18420000, 0x10a20000, 0x13020000, 0x13c20000,
	0x17320000, 0x17420000, 0x18220000, 0x18620000, 0x1bd20000, 0x1be20000, 0x1bf20000, 0x17c20000, 0x17d20000, 0x17e20000,
	0x17f20000, 0x10420000, 0x10720000, 0x10030000, 0x18820000, 0x17720000, 0x18020000, 0x15510000,
};
static const uint32_t rest_memories[] = {
	0x15820000, 0x18c10000, 0x1a320000, 0x1a420000, 0x1a020000, 0x1d000000, 0x17020000, 0x19620000, 0x17520000, 0x19020000,
	0x19820000, 0x19920000, 0x19a20000, 0x18a20000, 0x10a20000, 0x13020000, 0x13c20000, 0x17320000, 0x17420000, 0x18220000,
	0x18620000, 0x17c20000, 0x17d20000, 0x17e20000, 0x17f20000, 0x18820000, 0x17720000, 0x18020000, 0x15510000,
};

static const struct rest rest_rows[] = {
	{ 0x1bc20104, ~0u, 0x7fffffff, REST_BUS }, { 0x1d00010c, ~0u, ~0u, REST_BUS }, { 0x17020400, ~0u, ~0u, REST_BUS },
	{ 0x17c20400, ~0u, ~0u, REST_BUS }, { 0x17d20400, ~0u, ~0u, REST_BUS }, { 0x17e20400, ~0u, ~0u, REST_BUS },
	{ 0x17f20400, ~0u, ~0u, REST_BUS }, { 0x1962040c, ~0u, ~0u, REST_BUS }, { 0x19620410, ~0u, ~0u, REST_BUS },
	{ 0x1bc3623c, 1u << 31, 0, REST_BUS }, { 0x1bd3623c, 1u << 31, 0, REST_BUS }, { 0x1be3623c, 1u << 31, 0, REST_BUS },
	{ 0x1bf3623c, 1u << 31, 0, REST_BUS },

	{ 0x1a030844, 1, 1, REST_CONTROLLER }, { 0x1d020844, 0x7f, 0x01, REST_CONTROLLER }, { 0x1d030844, 0x7f, 0x21, REST_CONTROLLER },
	{ 0x10020850, 0x1f, 0, REST_CONTROLLER }, { 0x18c00850, 0x1f, 1, REST_CONTROLLER }, { 0x1a330850, 1, 1, REST_CONTROLLER },
	{ 0x1bc00850, 1, 1, REST_CONTROLLER }, { 0x1bd00850, 1, 1, REST_CONTROLLER }, { 0x1be00850, 1, 1, REST_CONTROLLER },
	{ 0x1bf00850, 1, 1, REST_CONTROLLER }, { 0x1a300840, 1, 1, REST_CONTROLLER }, { 0x1a400840, 1, 1, REST_CONTROLLER },
	{ 0x1a030840, 1, 1, REST_CONTROLLER }, { 0x1d020840, 1, 0, REST_CONTROLLER }, { 0x1d030840, 1, 0, REST_CONTROLLER },
	{ 0x1d120840, 1, 0, REST_CONTROLLER },

	/* (the steps before what makes them needed) */
	{ 0x1d020834, ~0u, 0x8027ffff, REST_STEPS }, { 0x1d020838, ~0u, 0x00f041c3, REST_STEPS }, { 0x1d020830, 1, 1, REST_STEPS },
	{ 0x1d030834, ~0u, 0x8027ffff, REST_STEPS }, { 0x1d030838, ~0u, 0x00f041c3, REST_STEPS }, { 0x1d030830, ~0u, 0x3fc00401, REST_STEPS },
	{ 0x18400834, ~0u, 0x8027ffff, REST_STEPS }, { 0x18400838, ~0u, 0x00f041c3, REST_STEPS }, { 0x18400830, ~0u, 0x3fc00401, REST_STEPS },

	{ 0x18400820, 1, 1, REST_SHORT_STOP }, { 0x1bc00820, 1, 1, REST_SHORT_STOP }, { 0x1bd00820, 1, 1, REST_SHORT_STOP },
	{ 0x1be00820, 1, 1, REST_SHORT_STOP }, { 0x1bf00820, 1, 1, REST_SHORT_STOP }, { 0x1a030820, 1, 1, REST_SHORT_STOP },
	{ 0x1d020824, 1, 1, REST_SHORT_STOP }, { 0x1d020820, ~0u, ~0u, REST_SHORT_STOP }, { 0x1d030820, ~0u, ~0u, REST_SHORT_STOP },

	{ 0x19091140, ~0u, ~0u, REST_PICTURES }, { 0x19091940, ~0u, ~0u, REST_PICTURES }, { 0x19092140, ~0u, ~0u, REST_PICTURES },
	{ 0x19092940, ~0u, ~0u, REST_PICTURES }, { 0x19093140, ~0u, ~0u, REST_PICTURES }, { 0x19093940, ~0u, ~0u, REST_PICTURES },
	{ 0x19094140, ~0u, ~0u, REST_PICTURES }, { 0x19094940, ~0u, ~0u, REST_PICTURES }, { 0x19095140, ~0u, ~0u, REST_PICTURES },
	{ 0x19095940, ~0u, ~0u, REST_PICTURES }, { 0x19096140, ~0u, ~0u, REST_PICTURES }, { 0x19096940, ~0u, ~0u, REST_PICTURES },
	{ 0x19097354, ~0u, ~0u, REST_PICTURES }, { 0x19041a54, ~0u, ~0u, REST_PICTURES }, { 0x19042a54, ~0u, ~0u, REST_PICTURES },
	{ 0x19043a54, ~0u, ~0u, REST_PICTURES }, { 0x19044a54, ~0u, ~0u, REST_PICTURES }, { 0x19045a54, ~0u, ~0u, REST_PICTURES },
	{ 0x19046a54, ~0u, ~0u, REST_PICTURES }, { 0x19080a54, ~0u, ~0u, REST_PICTURES },

	{ 0x18a03064, 7, 6, REST_REQUESTS }, { 0x170030c0, 7, 6, REST_REQUESTS }, { 0x170030c4, 7, 6, REST_REQUESTS },
	{ 0x170030cc, 7, 6, REST_REQUESTS }, { 0x10a03024, 7, 6, REST_REQUESTS }, { 0x10a03018, 7, 6, REST_REQUESTS },
	{ 0x10a03014, 7, 6, REST_REQUESTS },

	{ 0x131011b4, 1u << 8, 1u << 8, REST_STORAGE },
};

/* whose power an address needs: its top twelve bits, and the part's place in the PMU (its status is 4 on) */
static const struct { uint16_t top, at; } rest_homes[] = {
	{ 0x18c, 0x1900 }, { 0x170, 0x1d80 }, { 0x196, 0x2000 }, { 0x175, 0x1e00 }, { 0x190, 0x1e80 }, { 0x198, 0x1f00 }, { 0x199, 0x1f80 },
	{ 0x19a, 0x2e00 }, { 0x18a, 0x2280 }, { 0x184, 0x2200 }, { 0x10a, 0x2380 }, { 0x173, 0x2500 }, { 0x174, 0x2580 }, { 0x182, 0x2880 },
	{ 0x186, 0x2600 }, { 0x17c, 0x2900 }, { 0x17d, 0x2980 }, { 0x17e, 0x2e80 }, { 0x17f, 0x2f00 }, { 0x188, 0x2d80 }, { 0x177, 0x2c00 },
	{ 0x180, 0x2c80 }, { 0x155, 0x2d00 },
};

#endif
