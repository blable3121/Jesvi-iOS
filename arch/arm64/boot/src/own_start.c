/* Part of the loader (included by loader.c, not compiled alone): the phone started like a phone: the kernel that came with the loader, by itself. */
/* ------------------------------------------------------------------------ */
/*
 * A payload with the entry "own-start" (mkpayload.py --own-start) holds all there is to start: the kernel, its images, its
 * arguments and the boot logo. Nothing but the logo is on the screen, from the loader's first moment to the window server's
 * first frame, and nobody is waited for but a computer that is there, for a moment.
 *
 * WHO WANTS THE LOADER INSTEAD gets it, with all its commands:
 *   - a computer that says anything (`fastboot getvar product`) in the first seconds. The kernel is started all the same
 *     once it has been silent for OWN_SILENCE_SECONDS, unless it said "oem stay";
 *   - a hand on volume up while the logo is there. Then the loader says so on the screen, and stays.
 *
 * AND WHAT COMES AFTER THE KERNEL: a system that was shut down switches the phone off; one that wanted to start again, or
 * that ended in any other way after its first OWN_WELL_SECONDS, starts again. One that did not get that far leaves the
 * phone in its recovery system, as everything does that goes wrong under this loader: a kernel that does not work is not
 * started over and over. For the same reason INFORM3 says "recovery" until the kernel has run that long.
 */
#define OWN_ALONE_MS            1200            /* for a computer to be noticed at all */
#define OWN_CABLE_MS            3000            /* ... and, once one is, for it to say something */
#define OWN_THERE_SECONDS       30              /* a computer that spoke this short a time ago is there */

enum own_next { OWN_STAY, OWN_OFF, OWN_AGAIN, OWN_RECOVERY };

/* What is done when the kernel is back: its reason (loader_return.c), how long it ran, who is there. */
static enum own_next
own_start_next(int started, uint64_t reason, uint64_t seconds, int somebody)
{
	/* (what was asked of the system itself is done, whoever else is there: a computer ends it with "oem stop") */
	if (started && (reason == 3 || reason == 4)) {
		return reason == 3 ? OWN_OFF : OWN_AGAIN;
	}
	if (somebody) {
		return OWN_STAY;
	}
	if (started && seconds >= OWN_WELL_SECONDS) {
		return OWN_AGAIN;
	}
	return OWN_RECOVERY;
}

#ifndef OWN_START_TEST
static int
volume_up_held(void)
{
	return exynos_key_held(ALIVE_GPA0_LEVELS, 3);
}

/* Is the loader wanted? Looked for as long as said above. */
static int
own_start_asked(int usb)
{
	uint64_t ms = counter_hz() / 1000, began = READ_SYSREG(CNTVCT_EL0), noticed = 0, spoke = host_last_cmd;

	for (;;) {
		uint64_t now = READ_SYSREG(CNTVCT_EL0);

		if (volume_up_held()) {
			loader_stays = LOADER_STAYS;
			return 1;
		}
		if (usb) {
			usb_poll_command();
			if (host_last_cmd != spoke) {
				return 1;
			}
			if (usb_connected && noticed == 0) {
				noticed = now;
			}
		}
		if (noticed != 0 ? now - noticed > OWN_CABLE_MS * ms : now - began > OWN_ALONE_MS * ms) {
			return 0;
		}
	}
}

static void
own_start(void)
{
	int usb = usb_start(), asked = own_start_asked(usb);

	for (;;) {
		uint64_t began;
		int started;

		if (asked) {
			if (loader_stays == LOADER_STAYS) {
				screen_quiet = 0;
				console_banner();
				print("The loader stays: volume up was held.\nA computer can talk to it now (fastboot).\n"
				    "Hold power and volume down to start again.\n");
			}
			if (usb) {
				loader_stays = loader_stays == LOADER_STAYS ? LOADER_STAYS : LOADER_STAYS_A_WHILE;
				usb_command_loop();     /* (comes back when the computer has gone) */
				loader_stays = 0;
			} else {
				for (;;) {              /* (the watchdog, not fed for good, ends this) */
					wdt_pet();
					BS->stall(100000);
				}
			}
			if (!payload_is_own) {
				restart(2);             /* (another kernel was sent in the place of the phone's own) */
			}
		}
		began = READ_SYSREG(CNTVCT_EL0);
		own_running = 1;
		loader_ctx[CTX_REASON] = 0;     /* (a kernel that hangs says none: not the one before it) */
		set_result("running", 0, 0);
		started = run_kernel(0, 0);
		own_running = 0;
		switch (own_start_next(started, loader_ctx[CTX_REASON], seconds_since(began),
		    volume_up_held() || seconds_since(host_last_cmd) < OWN_THERE_SECONDS)) {
		case OWN_STAY:
			asked = 1;
			break;
		case OWN_OFF:
			power_off();
			restart(2);
			break;
		case OWN_AGAIN:
			restart(2);
			break;
		case OWN_RECOVERY:
			restart(0);
			break;
		}
	}
}
#endif
