/*
 * The registers of an Exynos 990 phone's main power chip, an S2MPS19. The processors have no bus to it: the APM has, and
 * is asked (board/exynos_clock.c, after hakios_exynos_clock_init()). A register's number has the chip's block in bits
 * 8 to 11: 0 the whole chip's, 1 its supplies', 2 its clock's. A question waits for the APM's answer, some 10 us: not
 * from an interrupt, nor on the run's way out.
 */
#ifndef HAKIOS_EXYNOS_POWER_H
#define HAKIOS_EXYNOS_POWER_H

#include <stdbool.h>
#include <stdint.h>

#define EXYNOS_POWER_LDO21      0x15a           /* its control: 7-6 on (3: always), 5-0 the voltage, 0.7 V and 25 mV a step */
#define EXYNOS_POWER_LDO_ON     0xc0u

bool hakios_exynos_power_read(uint32_t reg, uint32_t *value);
bool hakios_exynos_power_write(uint32_t reg, uint32_t value);

#endif /* HAKIOS_EXYNOS_POWER_H */
