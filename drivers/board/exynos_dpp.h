/*
 * An Exynos 990's display controller showing a picture of any size over the whole panel (exynos_dpp.c), for the
 * display driver (drivers/iokit/MiniIOMobileFramebuffer.cpp).
 */
#ifndef HAKIOS_EXYNOS_DPP_H
#define HAKIOS_EXYNOS_DPP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The window that shows the firmware's framebuffer found, and the channel with the scaler made ready. False: another
 * SoC, or a controller not set the way this driver takes it for; nothing has been changed then. */
bool hakios_exynos_scan_start(uint64_t framebuffer, uint32_t width, uint32_t height);

/* The picture at PHYS (32 bits a pixel, BGRA, below 4 GB) over the panel from the next refresh on, LIGHT of 255 bright.
 * The firmware's framebuffer goes back to the channel the firmware had it in. */
void hakios_exynos_scan_show(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride, uint32_t light);

/* Has the controller taken what was shown last? */
bool hakios_exynos_scan_taken(void);

/* What went wrong at the scaler's channel since the last look (its interrupts' bits, cleared by it); 0: nothing. */
uint32_t hakios_exynos_scan_errors(void);

#ifdef __cplusplus
}
#endif

#endif
