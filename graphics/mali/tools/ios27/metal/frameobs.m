/*
 * frameobs (part of sbmtlc.dylib / m.dylib): when does an app's main thread wake, commit its CoreAnimation transaction, and
 * go back to sleep? A diagnostic for docs/ios27/PACING.md, to line up a client's commits with the framebuffer's ticks
 * (the kernel's FBT ring, kern.hakios.sweetfb_trace_go): a refresh that shows no new frame while the render server is
 * on time is a refresh whose client commit came after the server's frame started.
 *
 * OFF by default: it does something only when /private/var/local/frameobs_on exists when the process starts, and only in
 * the processes named in it (one name a line, e.g. "SpringBoard" and "Preferences"; an empty file means SpringBoard and
 * Preferences). Then three observers go on the main run loop, in every mode:
 *   W  kCFRunLoopAfterWaiting   (the thread woke: a display link, a touch, a timer, a message)
 *   C  kCFRunLoopBeforeWaiting, order 1999999 (just before CoreAnimation's own commit observer, order 2000000)
 *   Z  kCFRunLoopBeforeWaiting, order INT_MAX (after it: the transaction has been sent)
 * On iOS 27 UIKit commits from inside its own update cycle, not from CoreAnimation's BeforeWaiting observer, so Z - C is
 * a few microseconds and W..C is the frame's work with its commit inside: a W..C span that ends before a tick is a commit
 * the render server had in time. While a list scrolls the loop may not sleep between frames, and one W..C span then holds
 * several frames. Events go to a ring and, every 2 s, to the console: "FO[pid name]: <mach time of the first>
 * <us><W|C|Z> ..." (times in us from the first). tools/ios27/speed/frameobs-phase.py lines them up with the FBT ring.
 * Nothing is changed in the app; nothing of Apple's is copied (public CoreFoundation run loop API only).
 */
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FRAMEOBS_ON_FILE "/private/var/local/frameobs_on"
#define FRAMEOBS_RING 16384

static struct {
	uint64_t at;
	char what;
} frameobs_ring[FRAMEOBS_RING];
static uint32_t frameobs_wr, frameobs_rd;
static int frameobs_con = -1;

static void frameobs_ev(char what)
{
	uint32_t i = __atomic_fetch_add(&frameobs_wr, 1, __ATOMIC_RELAXED);
	if (i - __atomic_load_n(&frameobs_rd, __ATOMIC_ACQUIRE) >= FRAMEOBS_RING) {
		return;    /* full: dropped (the flush keeps up at 2 s with ~200 events a second) */
	}
	frameobs_ring[i % FRAMEOBS_RING].at = mach_absolute_time();
	frameobs_ring[i % FRAMEOBS_RING].what = what;
}

static void frameobs_cb(CFRunLoopObserverRef o, CFRunLoopActivity a, void *info)
{
	(void)o;
	frameobs_ev(a == kCFRunLoopAfterWaiting ? 'W' : (char)(intptr_t)info);
}

static void frameobs_flush(void)
{
	uint32_t rd = frameobs_rd, wr = __atomic_load_n(&frameobs_wr, __ATOMIC_ACQUIRE);
	if (wr - rd > FRAMEOBS_RING) {
		wr = rd + FRAMEOBS_RING;
	}
	if (wr == rd || frameobs_con < 0) {
		return;
	}
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	char line[1100];
	uint64_t base = frameobs_ring[rd % FRAMEOBS_RING].at;
	int head = snprintf(line, sizeof line, "FO[%d %s]: %llu", getpid(), getprogname(), base), n = head;
	for (uint32_t i = rd; i < wr; i++) {
		uint64_t us = (frameobs_ring[i % FRAMEOBS_RING].at - base) * tb.numer / tb.denom / 1000;
		n += snprintf(line + n, sizeof line - n, " %llu%c", us, frameobs_ring[i % FRAMEOBS_RING].what);
		if (n > 900) {
			line[n++] = '\n';
			write(frameobs_con, line, n);
			n = head;
			usleep(2000);    /* the USB console reader is slow: do not flood it */
		}
	}
	if (n > head) {
		line[n++] = '\n';
		write(frameobs_con, line, n);
	}
	__atomic_store_n(&frameobs_rd, wr, __ATOMIC_RELEASE);
}

/* the process is one of the names in the switch file (an empty file: SpringBoard and Preferences) */
static int frameobs_wanted(void)
{
	int fd = open(FRAMEOBS_ON_FILE, O_RDONLY);
	if (fd < 0) {
		return 0;
	}
	char buf[512];
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	const char *me = getprogname();
	if (n <= 0) {
		return strcmp(me, "SpringBoard") == 0 || strcmp(me, "Preferences") == 0;
	}
	buf[n] = 0;
	for (char *s = buf, *e; *s; s = e) {
		e = strchr(s, '\n');
		if (e) {
			*e++ = 0;
		} else {
			e = s + strlen(s);
		}
		if (strcmp(s, me) == 0) {
			return 1;
		}
	}
	return 0;
}

__attribute__((constructor)) static void frameobs_init(void)
{
	if (!frameobs_wanted()) {
		return;
	}
	frameobs_con = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	CFRunLoopRef rl = CFRunLoopGetMain();
	CFRunLoopObserverRef w = CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, 0, frameobs_cb, NULL);
	CFRunLoopObserverContext cc = { 0, (void *)(intptr_t)'C', NULL, NULL, NULL }, zc = { 0, (void *)(intptr_t)'Z', NULL, NULL, NULL };
	CFRunLoopObserverRef c = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, 1999999, frameobs_cb, &cc);
	CFRunLoopObserverRef z = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, INT_MAX, frameobs_cb, &zc);
	CFRunLoopAddObserver(rl, w, kCFRunLoopCommonModes);
	CFRunLoopAddObserver(rl, c, kCFRunLoopCommonModes);
	CFRunLoopAddObserver(rl, z, kCFRunLoopCommonModes);
	if (frameobs_con >= 0) {
		char s[128];
		int n = snprintf(s, sizeof s, "FO[%d %s]: on (main run loop: W woke, C before the commit, Z after it)\n", getpid(), getprogname());
		write(frameobs_con, s, n);
	}
	static dispatch_source_t t;
	t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, 100 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(t, ^{ frameobs_flush(); });
	dispatch_resume(t);
}
