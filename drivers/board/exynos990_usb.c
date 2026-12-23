/*
 * The Exynos 990's side of its USB port (dwc3.c): the USB 2.0 PHY up in device mode, and the restart into recovery.
 *
 * The PHY's sequence is Mu-Silicium's (Silicon/Samsung/S5E9830Pkg/Library/PlatformUsbfnLib/BoardInit.c, BSD-2-Clause), as
 * the iOS 16.5 port ran it on an SM-G980F: isolation off, the PHYs in reset, UTMI out of suspend, VBUS said to be there
 * (its pad is not wired to the PHY), the tuning, power, the reset let go, the USB 3 side held idle. The clocks are as the
 * boot left them. The restart is Samsung's own (sec_reboot.c, exynos-reboot.c): S-Boot reads the PMU's INFORM3.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "dwc3.h"
#include "kernel.h"
#include "log.h"
#define HAKIOS_MMIO_SYNC
#include "mmio.h"

#define PMU                     0x15860000ull
#define PMU_RST_STAT            0x0404u
#define PMU_USB_PHY             0x072cu                 /* bit 0: not isolated */
#define PMU_INFORM2             0x0808u                 /* [23:16] 0x4e: a restart, not into the charging screen */
#define PMU_INFORM3             0x080cu                 /* why */
#define  INFORM3_RECOVERY       0x12345604u
#define PMU_SWRESET             0x3a00u

#define USBCON                  0x10c00000ull
#define VERSION                 0x00u
#define LINK_CTRL               0x04u
#define  LINK_FORCE_QACT        (1u << 8)
#define  LINK_NO_QACT           (0xfu << 9)             /* not from ID, VBUS, BVALID or the link's gate */
#define  LINK_FILTER_BYPASS     (0xfu << 4)
#define  LINK_PIPE3_FORCE       (1u << 16)
#define  LINK_PIPE3_STATUS      (1u << 17)
#define  LINK_PIPE3_IDLE        (1u << 18)
#define LINK_PORT               0x08u
#define  LINK_PORT_OCD          (3u << 2)
#define CLKRST                  0x20u
#define  CLKRST_PORT            (1u << 1)
#define  CLKRST_PHY30           (1u << 3)
#define  CLKRST_PHY30_SELECT    (1u << 2)
#define  CLKRST_PHY20           (1u << 13)
#define  CLKRST_PHY20_SELECT    (1u << 12)
#define COMBO_PMA               0x48u
#define  COMBO_PMA_LOW_POWER    (1u << 4)
#define UTMI                    0x50u
#define  UTMI_SUSPEND           (3u << 0)
#define  UTMI_PULLDOWNS         (3u << 2)
#define  UTMI_VBUS              (3u << 4)               /* VBUS and BVALID said to be there */
#define HSP                     0x54u
#define  HSP_COMMON_ON          (1u << 8)
#define  HSP_UTMI_SUSPEND       (1u << 9)
#define  HSP_VBUS               (3u << 12)
#define HSP_TUNE                0x58u
#define  HSP_TUNE_MASK          (0xfu << 28 | 3u << 21 | 3u << 18 | 7u << 8 | 7u)       /* all of them at their most */
#define HSP_TEST                0x5cu
#define  HSP_TEST_OFF           (1u << 24)              /* SIDDQ */

static vm_offset_t pmu, usbcon;

static void
change(vm_offset_t address, uint32_t clear, uint32_t set)
{
	wr(address, (rd(address) & ~clear) | set);
}

static bool
mapped(void)
{
	if (pmu == 0) {
		pmu = ml_io_map(PMU, 0x4000);
		usbcon = ml_io_map(USBCON, 0x1000);
	}
	return pmu != 0 && usbcon != 0;
}

static int
phy_on(void)
{
	uint32_t version;

	if (!mapped()) {
		return ENOMEM;
	}
	change(pmu + PMU_USB_PHY, 0, 1);
	delay(10);
	version = rd(usbcon + VERSION);
	if (version == 0 || version == 0xffffffffu) {
		hakios_say("usb: exynos990: the PHY's block does not answer (%08x)\n", version);
		return ENXIO;
	}
	change(usbcon + LINK_CTRL, LINK_FORCE_QACT, LINK_NO_QACT);
	delay(500);
	change(usbcon + LINK_CTRL, 0, LINK_FORCE_QACT);
	delay(500);
	change(usbcon + CLKRST, 0, CLKRST_PHY20 | CLKRST_PHY20_SELECT | CLKRST_PHY30 | CLKRST_PHY30_SELECT);
	change(usbcon + UTMI, UTMI_SUSPEND | UTMI_PULLDOWNS, 0);
	change(usbcon + HSP, 0, HSP_UTMI_SUSPEND | HSP_COMMON_ON);
	delay(100);
	change(usbcon + LINK_CTRL, 0, LINK_FILTER_BYPASS);
	change(usbcon + UTMI, 0, UTMI_VBUS);
	change(usbcon + HSP, 0, HSP_VBUS);
	change(usbcon + HSP_TUNE, 0, HSP_TUNE_MASK);
	change(usbcon + HSP_TEST, HSP_TEST_OFF, 0);
	delay(10);
	change(usbcon + CLKRST, CLKRST_PHY20 | CLKRST_PHY30 | CLKRST_PORT, CLKRST_PHY20_SELECT);
	delay(75);
	change(usbcon + LINK_CTRL, LINK_PIPE3_STATUS, LINK_PIPE3_FORCE | LINK_PIPE3_IDLE);
	change(usbcon + COMBO_PMA, 0, COMBO_PMA_LOW_POWER);
	change(usbcon + LINK_PORT, 0, LINK_PORT_OCD);
	return 0;
}

/* The other way round (phy-exynos-usb3p1.c's config_host_mode): both lines pulled down, no 5 V to be told of. */
static int
phy_host(void)
{
	const int error = phy_on();

	if (error == 0) {
		change(usbcon + UTMI, UTMI_VBUS, UTMI_PULLDOWNS);
		change(usbcon + HSP, HSP_VBUS, 0);
	}
	return error;
}

static void
phy_off(void)
{
	change(usbcon + UTMI, UTMI_VBUS | UTMI_PULLDOWNS, UTMI_SUSPEND);
	change(usbcon + HSP, HSP_VBUS, 0);
	change(usbcon + HSP_TEST, 0, HSP_TEST_OFF);
	change(usbcon + CLKRST, 0, CLKRST_PHY20 | CLKRST_PHY20_SELECT | CLKRST_PHY30 | CLKRST_PHY30_SELECT);
	change(pmu + PMU_USB_PHY, 1, 0);
}

static void
recovery(void)
{
	if (!mapped()) {
		return;
	}
	change(pmu + PMU_INFORM2, 0xffu << 16, 0x4eu << 16);
	wr(pmu + PMU_INFORM3, INFORM3_RECOVERY);
	wr(pmu + PMU_RST_STAT, 0);
	wr(pmu + PMU_SWRESET, 1u << 1);
	delay(1000000);
}

const struct dwc3_phy hakios_exynos990_usb = {
	.soc = "exynos990",
	.dwc3 = 0x10e00000,
	.on = phy_on,
	.off = phy_off,
	.host = phy_host,
	/* UTMI 16 bits wide, its turnaround 5; the reference clock's adjustment for this chip; no SuperSpeed */
	.gusb2_clear = 0xfu << 10 | 1u << 4 | 1u << 3,
	.gusb2_set = 5u << 10 | 1u << 3,
	.gfladj_clear = 0x7fu << 24 | 1u << 23 | 0x3fffu << 8 | 1u << 7 | 0x3fu,
	.gfladj_set = 0xcu << 24 | 1u << 23 | 1u << 7 | 0x20u,
	.gusb3_set = 1u << 17,
	/* the reference clock is 20 MHz: 50 ns; retries by itself; a request's packets not all in one microframe; a silent device
	 * given up on late */
	.guctl_clear = 0x3ffu << 22 | 0x7ffu,
	.guctl_set = 50u << 22 | 1u << 17 | 1u << 14 | 200u,
	.recovery = recovery,
};
