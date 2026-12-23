/*
 * The PCI Express port of an Exynos 990 that has the Wi-Fi chip on it (board/exynos_pcie.c): one lane, one device behind
 * it, at bus 1, device 0.
 *
 *   exynos_pcie_survey()       what the port's clocks and pins are, to the log. Reads only.
 *   exynos_pcie_start()        clocks, PHY, reset, link; true: the device's configuration space can be read
 *   exynos_pcie_stop()         the device held in reset and the port quiet
 *   exynos_pcie_config()       a word of the device's configuration space (all ones: nobody answered)
 *   exynos_pcie_rest()         whether the link may sleep by itself: 0 no, 1 lightly, 2 deeply
 *   exynos_pcie_interrupt()    who is called, in interrupt context, when the device pulls its line
 *
 * The device's memory is at EXYNOS_PCIE_MEMORY for both sides: what its BARs are set to is where the processor reads it.
 * What it reads and writes of the phone's memory is by physical address, and past the processor's caches.
 */
#ifndef HAKIOS_EXYNOS_PCIE_H
#define HAKIOS_EXYNOS_PCIE_H

#include <stdbool.h>
#include <stdint.h>

#define EXYNOS_PCIE_MEMORY              0x11000000u
#define EXYNOS_PCIE_MEMORY_SIZE         0x00ff0000u

void     exynos_pcie_survey(void);
bool     exynos_pcie_start(void);
void     exynos_pcie_stop(void);
void     exynos_pcie_rest(unsigned level);
uint32_t exynos_pcie_state(void);
bool     exynos_pcie_up(void);
uint32_t exynos_pcie_config(unsigned reg);
void     exynos_pcie_config_set(unsigned reg, uint32_t value);
/* memory the device may read and write (it may touch none before): whole pieces of 64 KB */
bool     exynos_pcie_memory(uint64_t physical, uint64_t size, bool open);
void     exynos_pcie_errors(void);                      /* what each end has noted against the other, to the log */
bool     exynos_pcie_interrupt(void (*function)(void *context), void *context);

#endif /* HAKIOS_EXYNOS_PCIE_H */
