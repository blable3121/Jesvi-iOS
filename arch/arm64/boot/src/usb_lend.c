/* Part of the loader (included by loader.c, not compiled alone): the USB port lent to the kernel, and taken back. */
/*
 * The phone has one port. While a kernel runs it is this loader's, for the commands of a computer; with headphones in it
 * there is no computer, and the kernel drives the controller itself, as a host. It says so in struct kernel_live
 * (usb_wanted), and touches nothing before this loader has let go (usb_lent). When it wants the port no longer, or is no
 * longer there, the firmware's driver starts the controller from its reset, and a computer finds the loader again.
 *
 *   oem lend SECONDS      the same without a kernel or headphones: let go, and taken back after that long
 */
static int usb_is_lent;
static uint64_t usb_lend_until;         /* (the counter's) "oem lend": 0, or when it ends */

static void
usb_lend(void)
{
	volatile struct kernel_live *live = (volatile struct kernel_live *)(uintptr_t)running_live;
	const int knows = live != NULL && live->magic5 == KERNEL_LIVE_MAGIC5;
	int wanted = knows && live->usb_wanted != 0;

	if (usb_lend_until != 0) {
		if (READ_SYSREG(CNTVCT_EL0) < usb_lend_until) {
			wanted = 1;
		} else {
			usb_lend_until = 0;
		}
	}
	if (wanted && !usb_is_lent && USB != NULL && USB == &usbfn_device) {
		usb_is_lent = 1;
		usb_connected = 0;
		usb_rx_queued = 0;
		print("usb: the port is let go of%s\n", usbfn_stop() ? "" : " (the firmware's driver would not stop)");
	} else if (!wanted && usb_is_lent) {
		const efi_status s = USB->start_ex(&usb_set);

		usb_is_lent = 0;
		print("usb: the port is taken back (%x)\n", s);
	}
	if (knows && live->usb_lent != (uint64_t)usb_is_lent) {
		__asm__ volatile ("dmb ish" : : : "memory");
		live->usb_lent = (uint64_t)usb_is_lent;
	}
}
