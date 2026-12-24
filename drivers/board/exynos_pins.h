/*
 * The pins of an Exynos 990: which block, which bank of it, which of the bank's eight -- one number, EXYNOS_PIN(). A bank
 * is 0x20 bytes: four bits a pin for what it is (0 an input, 1 an output, 0xf an interrupt, the rest the block's
 * functions), a bit a pin for its level, four bits a pin for its pull. Bank and pin are the device tree's (gpp5-6), the
 * bank's place in its block Samsung's pinctrl driver's (exynos9830_pin_banks).
 *
 * With I2C_GPIO_OWN_PINS it is also what board/i2c_gpio.h needs of pins. The file that includes this one has rd() and
 * wr() (board/mmio.h) and calls exynos_pins_map().
 *
 * A bank's registers are shared by its eight pins, and are read, changed and written back here without a lock (one held
 * by a stopped processor would hang a panic's way out): so the pins of one bank are changed by one driver only. gpp1 has
 * two buses on it, and their drivers take turns: exynos_bank_take(), which gives up after a while.
 */
#ifndef HAKIOS_EXYNOS_PINS_H
#define HAKIOS_EXYNOS_PINS_H

#include "kernel.h"
#include "time.h"

enum exynos_pin_block { PINS_ALIVE, PINS_PERIC0, PINS_PERIC1, PINS_HSI1, PINS_CMGP, PINS_VTS, PINS_BLOCKS };
/* (the last is in a part of the chip that is not always under power: not to be touched before it is) */
static const uint32_t exynos_pin_block_at[PINS_BLOCKS] = { 0x15850000, 0x10430000, 0x10730000, 0x13040000, 0x15c30000, 0x15580000 };
static vm_offset_t exynos_pins[PINS_BLOCKS];

#define EXYNOS_PIN(block, bank, pin)    ((unsigned)(block) << 16 | (bank) << 4 | (pin))
#define PIN_BANK(pin)                   (exynos_pins[(pin) >> 16] + ((pin) >> 4 & 0xfff))
#define PIN_OF(pin)                     ((pin) & 7)
#define BANK_FUNCTION                   0x00
#define BANK_LEVEL                      0x04
#define BANK_PULL                       0x08
#define BANK_DRIVE                      0x0c
#define PIN_INPUT                       0u
#define PIN_OUTPUT                      1u
#define PIN_INTERRUPT                   0xfu    /* (its level can still be read) */

/*
 * A bank's word is changed by reading and writing it, and two drivers may have pins in one bank (the touch screen's bus and the
 * back camera's, gpp5): one at a time, and nothing in between, or one's change takes the other's back.
 */
extern uint32_t hakios_exynos_pins_busy;        /* (board/board.c) */

static inline void
exynos_pins_change(vm_offset_t at, uint32_t clear, uint32_t set)
{
	const boolean_t were_on = ml_set_interrupts_enabled(FALSE);

	/* (a change takes a microsecond; one that never ends is that of a processor stopped in the middle of it, at the run's end) */
	for (unsigned tries = 0; tries < 200000 && __atomic_exchange_n(&hakios_exynos_pins_busy, 1, __ATOMIC_ACQUIRE) != 0; tries++) {
	}
	wr(at, (rd(at) & ~clear) | set);
	__atomic_store_n(&hakios_exynos_pins_busy, 0, __ATOMIC_RELEASE);
	ml_set_interrupts_enabled(were_on);
}

static inline bool
exynos_pins_map(void)
{
	for (unsigned i = 0; i < PINS_BLOCKS; i++) {
		if (exynos_pins[i] == 0 && (exynos_pins[i] = ml_io_map(exynos_pin_block_at[i], 0x1000)) == 0) {
			return false;
		}
	}
	return true;
}

static inline uint32_t
exynos_pin_field(unsigned pin, unsigned reg)
{
	return rd(PIN_BANK(pin) + reg) >> (PIN_OF(pin) * 4) & 0xf;
}

static inline void
exynos_pin_set_field(unsigned pin, unsigned reg, uint32_t value)
{
	exynos_pins_change(PIN_BANK(pin) + reg, 0xfu << (PIN_OF(pin) * 4), value << (PIN_OF(pin) * 4));
}

static inline bool
exynos_pin_level(unsigned pin)
{
	return rd(PIN_BANK(pin) + BANK_LEVEL) >> PIN_OF(pin) & 1;
}

static inline void
exynos_pin_function(unsigned pin, uint32_t function)
{
	exynos_pin_set_field(pin, BANK_FUNCTION, function);
}

static inline void __attribute__((unused))
exynos_pin_drive(unsigned pin, bool high)
{
	exynos_pins_change(PIN_BANK(pin) + BANK_LEVEL, 1u << PIN_OF(pin), high ? 1u << PIN_OF(pin) : 0);
	exynos_pin_function(pin, PIN_OUTPUT);
}

extern uint32_t hakios_exynos_bank_busy;        /* gpp1's (board/board.c) */

static inline bool __attribute__((unused))
exynos_bank_take(unsigned us)
{
	for (unsigned waited = 0; __atomic_exchange_n(&hakios_exynos_bank_busy, 1, __ATOMIC_ACQUIRE) != 0; waited += 10) {
		if (waited >= us) {
			return false;
		}
		spin_us(10);
	}
	return true;
}

static inline void __attribute__((unused))
exynos_bank_release(void)
{
	__atomic_store_n(&hakios_exynos_bank_busy, 0, __ATOMIC_RELEASE);
}

#ifdef I2C_GPIO_OWN_PINS
/*
 * The two lines of a bus by hand. The zero is written every time a line is driven: the register reads as the pins'
 * levels, so a neighbour's change writes a line that is high back as a one.
 */
struct i2c_gpio;
static inline void
i2c_gpio_line(unsigned pin, bool high)
{
	if (!high) {
		exynos_pins_change(PIN_BANK(pin) + BANK_LEVEL, 1u << PIN_OF(pin), 0);
	}
	exynos_pin_set_field(pin, BANK_FUNCTION, high ? PIN_INPUT : PIN_OUTPUT);
}

static inline bool
i2c_gpio_level(unsigned pin)
{
	return exynos_pin_level(pin);
}

static inline void i2c_gpio_found(struct i2c_gpio *bus);
static inline void i2c_gpio_put_back(const struct i2c_gpio *bus);
#include "i2c_gpio.h"

/* (what the pins are is all that is changed: the board has the pull-ups) */
static inline void
i2c_gpio_found(struct i2c_gpio *bus)
{
	bus->found_cfg[0] = exynos_pin_field(bus->sda, BANK_FUNCTION);
	bus->found_cfg[1] = exynos_pin_field(bus->scl, BANK_FUNCTION);
}

static inline void
i2c_gpio_put_back(const struct i2c_gpio *bus)
{
	exynos_pin_function(bus->sda, bus->found_cfg[0]);
	exynos_pin_function(bus->scl, bus->found_cfg[1]);
}
#endif /* I2C_GPIO_OWN_PINS */

#endif /* HAKIOS_EXYNOS_PINS_H */
