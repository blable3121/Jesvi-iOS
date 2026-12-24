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

/* The controller's addresses have 32 bits, this phone's memory lies above them: LENGTH bytes at PHYS (whole megabytes) put
 * where the controller sees them, by its own memory unit. False: that unit is not the one known, or full. */
bool hakios_exynos_scan_reach(uint64_t phys, uint64_t length);

/* The panel made to refresh 120 times a second, at a smaller size: pictures are shown over the whole of it as before, and
 * the firmware's framebuffer is on it. After hakios_exynos_scan_start(); may take a quarter of a second. False: this panel
 * is not known to, or it did not come to it, and it is as it was. */
bool hakios_exynos_scan_fast(void);

/* The panel as the firmware had it, and the memory unit off again, once the firmware's framebuffer is back on the panel:
 * before the kernel's memory goes. */
void hakios_exynos_scan_stop(void);

/* The picture at PHYS (32 bits a pixel, BGRA, below 4 GB or in what was put in reach) over the panel from the next refresh on, LIGHT of 255 bright.
 * The firmware's framebuffer goes back to the channel the firmware had it in. */
void hakios_exynos_scan_show(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride, uint32_t light);

/* Has the controller taken what was shown last? */
bool hakios_exynos_scan_taken(void);

/* What went wrong at the scaler's channel since the last look (its interrupts' bits, cleared by it; bit 31: an
 * address its memory unit does not know); 0: nothing. */
uint32_t hakios_exynos_scan_errors(void);

/* How bright the panel itself is, 0 to 1023 (5 is what Samsung calls its least; 0 is dark). From a thread: may sleep for a
 * frame. 1: it was told; 0: not now, to be tried again; -1: not a panel this is known for, nothing was done and never will be. */
int hakios_exynos_panel_light(uint32_t number);

/* Night Shift's and True Tone's matrix (colour_core.h), from the next frame on. False: it cannot be shown. */
bool hakios_exynos_colour(const int64_t matrix[9]);

/* The display is off (its picture black already): the panel may sleep; or it is to be lit: back when it is awake. From a thread. */
void hakios_exynos_panel_dark(bool dark);

/* The panel's own refresh, from the controller's interrupts: how many there were, when the last began (absolute time) and
 * how long the controller took to send the frame before it over. False: not started, or none came for a while. */
bool hakios_exynos_refresh_start(void);
bool hakios_exynos_refresh(uint32_t *count, uint64_t *began, uint64_t *sending);

#ifdef __cplusplus
}
#endif

#endif
