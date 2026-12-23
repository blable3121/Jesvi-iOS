/*
 * A chip that speaks I2C on two pins of an Exynos pin bank, for the tests of the drivers that drive such a bus by hand: the
 * bank's function and level registers, and what becomes of the two lines. A test has CHECK() and includes this after it.
 */
struct bank { uint32_t at, function, level; };
static bool absent;                                             /* nobody answers */
static unsigned addressed;

struct chip {
	struct bank *bank;
	unsigned scl, sda;
	void (*wrote)(const uint8_t *bytes, unsigned count);    /* a transfer's bytes, at its end or at a second start */
	uint8_t (*give)(void);                                  /* the next byte of an answer */
	bool (*has)(unsigned address);                          /* it answers to that */
	bool was_scl, was_sda, sda_low, active, reading, first;
	unsigned bit, count, hold;                              /* hold: looks at the clock it is held low for after a byte */
	uint8_t shift, out, in[160];
};

static bool low(const struct chip *c, unsigned pin) { return (c->bank->function >> pin * 4 & 0xf) == 1 && !(c->bank->level >> pin & 1); }
static unsigned stretch;

static void
wires(struct chip *c)
{
	bool scl = !low(c, c->scl) && c->hold == 0, sda = !(low(c, c->sda) || c->sda_low);

	CHECK(!((c->bank->function >> c->scl * 4 & 0xf) == 1 && (c->bank->level >> c->scl & 1)), "the clock driven high");
	CHECK(!((c->bank->function >> c->sda * 4 & 0xf) == 1 && (c->bank->level >> c->sda & 1)), "the data line driven high");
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
				addressed = c->shift >> 1;
				c->active = c->has(c->shift >> 1) && !absent;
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
	c->was_sda = !(low(c, c->sda) || c->sda_low);
}
