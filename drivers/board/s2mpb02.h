/* Samsung's S2MPB02 (s2mpb02.c): the cameras' supplies and the lamp of the Exynos 990 Galaxys. */
#ifndef HAKIOS_S2MPB02_H
#define HAKIOS_S2MPB02_H

#include <stdbool.h>
#include <stdint.h>

/* The bits MASK of register REG made BITS, and read back; false: the chip did not answer, or did not take them. */
bool hakios_s2mpb02_change(uint8_t reg, uint8_t mask, uint8_t bits);
bool hakios_s2mpb02_read(uint8_t reg, uint8_t *value);

#endif
