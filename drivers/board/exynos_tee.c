/*
 * TEEgris, the secure world of the Exynos Galaxys, asked whether it is there. The fingerprint scanner under the Exynos
 * 990's screen (Qualcomm's QBT2000, spi_4) belongs to it: this kernel cannot read the scanner, only ask the secure
 * world's fingerprint program. (Facts: the open kernel's drivers/misc/tzdev/tzdev_internal.h, tzdev_smc.h and
 * core/platform.c: a fast call, 32 bits wide, of owner 0x32, its number in the low half; 13: the version check, with
 * Linux's version and the driver's, 3.0.0. A version it can work with is answered with 0 or more.)
 *
 *   kern.hakios.tee   (root) read: the call is made and what came back in x0 to x3 is told. Nothing is made at start.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#define TEE_CALL(n)             (0x80000000u | 0x32000000u | (n))
#define TEE_CHECK_VERSION       TEE_CALL(13)
#define LINUX_4_19_87           (4u << 16 | 19u << 8 | 87u)
#define TZDEV_3_0_0             (3u << 16)

static int
sysctl_tee SYSCTL_HANDLER_ARGS
{
	register uint64_t x0 __asm__("x0") = TEE_CHECK_VERSION;
	register uint64_t x1 __asm__("x1") = LINUX_4_19_87;
	register uint64_t x2 __asm__("x2") = TZDEV_3_0_0;
	register uint64_t x3 __asm__("x3") = 0;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	char line[96];

	(void)oidp, (void)arg1, (void)arg2;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, sizeof(line));
	}
	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6) : :
	    "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	snprintf(line, sizeof(line), "%#llx %#llx %#llx %#llx", x0, x1, x2, x3);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, tee, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_tee, "A",
    "TEEgris asked for its version: x0 to x3 of its answer");
