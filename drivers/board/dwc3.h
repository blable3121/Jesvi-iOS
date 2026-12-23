/*
 * What the USB controller's driver (dwc3.c, a DesignWare DWC3 as a device) needs of the SoC it is in: where it is, and its
 * PHY brought up and put away. One of these a SoC (exynos990_usb.c).
 */
#ifndef _HAKIOS_DWC3_H_
#define _HAKIOS_DWC3_H_

#include <mach/mach_types.h>
#include <stdint.h>

struct dwc3_phy {
	const char *soc;                /* the SoC file's name */
	uint64_t dwc3;                  /* the controller's registers: 64 KB */
	int (*on)(void);                /* power and PHY up, high speed; 0 or an errno */
	void (*off)(void);              /* ... and away (interrupts may be off) */
	/* after the core's reset: bits of GUSB2PHYCFG cleared and set, of GFLADJ, set in GUSB3PIPECTL */
	uint32_t gusb2_clear, gusb2_set, gfladj_clear, gfladj_set, gusb3_set;
	int (*host)(void);              /* on(), and then as the side that gives the 5 V; NULL: not known how */
	uint32_t guctl_clear, guctl_set; /* as a host: GUCTL, the reference clock's period among it */
	void (*recovery)(void);         /* the phone restarted into its recovery system; NULL: not known how */
};

extern const struct dwc3_phy hakios_exynos990_usb;

void hakios_usb_init(void);
void hakios_usb_quiesce(void);

/* The controller as a host, for whoever drives its xHCI: where its registers are, or 0. Then it is put away. */
vm_offset_t hakios_dwc3_host(void);
void hakios_dwc3_host_end(void);

#endif /* _HAKIOS_DWC3_H_ */
