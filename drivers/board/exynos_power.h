/*
 * The registers of an Exynos 990 phone's power chips, an S2MPS19 and beside it an S2MPS22. The processors have no bus to
 * them: the APM has, and is asked (board/exynos_clock.c, after hakios_exynos_clock_init()). A register's number has the
 * chip's block in bits 8 to 11: 0 the whole chip's, 1 its supplies', 2 its clock's; and bit 12 for the second chip. A
 * question waits for the APM's answer, some 10 us: not from an interrupt, nor on the run's way out.
 *
 * And the power of the chip's parts, which the PMU gives and takes (board/exynos_cores.c).
 */
#ifndef HAKIOS_EXYNOS_POWER_H
#define HAKIOS_EXYNOS_POWER_H

#include <stdbool.h>
#include <stdint.h>

#define EXYNOS_POWER_LDO13      0x152           /* the microphones' supplies: 1.8 V with nothing in 5-0 */
#define EXYNOS_POWER_LDO14      0x153
#define EXYNOS_POWER_SUB_LDO4   0x112d          /* the speakers' amplifiers' 1.8 V, the second chip's */
#define EXYNOS_POWER_SUB_LDO5   0x112e          /* the camera PHYs' 0.85 V and 1.8 V */
#define EXYNOS_POWER_SUB_LDO6   0x112f
#define EXYNOS_POWER_LDO21      0x15a           /* its control: 7-6 on (3: always), 5-0 the voltage, 0.7 V and 25 mV a step */
#define EXYNOS_POWER_LDO_ON     0xc0u

bool hakios_exynos_power_read(uint32_t reg, uint32_t *value);
bool hakios_exynos_power_write(uint32_t reg, uint32_t value);

/* a part under power, and open to the processors as the firmware keeps it: AT, its place in the PMU, ACCESS, the firmware's word for it */
bool hakios_exynos_part_on(uint32_t at, uint32_t access);
bool hakios_exynos_part_off(uint32_t at);
void hakios_exynos_rests(uint32_t home);        /* the clocks of the part at HOME told to stand still by themselves (exynos_rest.h) */

#endif /* HAKIOS_EXYNOS_POWER_H */
