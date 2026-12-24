/*
 * libhakios-tilt.dylib, in SpringBoard: the lock screen's wallpaper moves behind the glass as the phone is turned, and comes
 * back to its place when it is held still.
 *
 * Apple's own effect is drawn from a picture taken apart by the neural engine, and turned by the motion processor; there
 * is neither here. The wallpaper's window is moved instead: a little larger than the screen, shifted and tilted
 * against the phone's turn, which is the gyroscope's rate added up and let go of with TAU. The gyroscope is read (and kept
 * on: board/motion.c, kern.hakios.motion_turn) while the lock screen shows, once a frame. While nothing moves, nothing is
 * set, and the screen is not drawn again. With Reduce Motion, or boot-arg tilt=0: nothing at all.
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "../../include/board/motion.h"

#define TAU             1.6             /* s: how fast a turn is forgotten */
#define TURN_MOST       0.30            /* rad: a turn beyond it moves it no further */
#define SHIFT_X         17.0            /* points, at the most */
#define SHIFT_Y         26.0
#define TILT            0.055           /* rad, at the most */
#define LARGER          0.115           /* so that its edge stays outside the screen */
#define EASE            0.35            /* s: how fast it grows larger and small again */
#define SMOOTH          0.045           /* s: a hand's tremor taken out */

extern BOOL UIAccessibilityIsReduceMotionEnabled(void);

@interface HakiosTilt : NSObject
@end

@implementation HakiosTilt {
	CADisplayLink *link;
	CALayer *moved;
	NSMutableArray<CALayer *> *copies;      /* of the wallpaper's front part, in the lock screen's own window */
	double turn[2], shown[2], size, last;
	uint64_t gyro_time;
	double told_at;
	BOOL told;
}

static id
call(id object, const char *name)
{
	SEL sel = sel_registerName(name);

	return [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

static BOOL
is(id object, const char *name)
{
	SEL sel = sel_registerName(name);

	return [object respondsToSelector:sel] && ((BOOL (*)(id, SEL))objc_msgSend)(object, sel);
}

static BOOL
lock_screen_shows(void)
{
	return is(call(objc_getClass("SBCoverSheetPresentationManager"), "sharedInstanceForMainDisplayIfExists"), "isVisible") &&
	    is(call(objc_getClass("SBBacklightController"), "sharedInstanceForMainDisplayIfExists"), "screenIsOn");
}

static char tilt_args[1024];

/* boot-arg tilt_say=1: what there is, for finding out what is to be moved */
static void
tell(int fd, CALayer *layer, unsigned depth)
{
	const CGRect f = layer.frame;
	id view = layer.delegate;

	if (layer == nil || depth > 14 || layer.hidden || layer.opacity < 0.01f) {
		return;
	}
	dprintf(fd, "tilt: %*s%s %s %.0f,%.0f %.0fx%.0f o%.2f%s\n", depth * 1, "", object_getClassName(layer), view ? object_getClassName(view) : "-",
	    f.origin.x, f.origin.y, f.size.width, f.size.height, (double)layer.opacity, layer.contents ? " c" : "");
	for (CALayer *under in layer.sublayers) {
		tell(fd, under, depth + 1);
	}
}

/* The lock screen shows the front part of the wallpaper again over the clock (a portal in a "floating layer replica"). A portal
 * does not take part in what its source's window does: it is moved alike. */
static void
find_copies(CALayer *layer, unsigned depth, NSMutableArray<CALayer *> *into)
{
	id view = layer.delegate;

	if (view != nil && strstr(object_getClassName(view), "FloatingLayerReplica") != NULL) {
		[into addObject:layer];
		return;
	}
	for (CALayer *under in depth < 16 ? layer.sublayers : nil) {
		find_copies(under, depth + 1, into);
	}
}

/* Every quarter of a second: whether the lock screen shows. The frames are asked for only while it does. */
- (void)look
{
	const BOOL on = lock_screen_shows() && !UIAccessibilityIsReduceMotionEnabled();

	if (on && link == nil) {
		id scenes = call(call(objc_getClass("UIApplication"), "sharedApplication"), "windowSceneManager");
		id window = call(call(call(scenes, "embeddedDisplayWindowScene"), "wallpaperController"), "wallpaperWindow");

		moved = call(call(call(window, "rootViewController"), "view"), "layer");
		copies = [NSMutableArray array];
		for (id w in ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)(objc_getClass("UIWindow"),
		    sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), YES, YES)) {
			if (strstr(object_getClassName(w), "CoverSheetWindow") != NULL) {
				find_copies(call(w, "layer"), 0, copies);
			}
		}
		if (!told) {
			const int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

			told = YES;
			if (fd >= 0) {
				if (strstr(tilt_args, "tilt_say=1") != NULL) {
					for (id w in ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)(objc_getClass("UIWindow"),
					    sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), YES, YES)) {
						dprintf(fd, "tilt: window %s\n", object_getClassName(w));
						tell(fd, call(w, "layer"), 1);
					}
				}
				dprintf(fd, "hakios: tilt: the wallpaper's window %s, its layer %s, %lu copies\n", window ? object_getClassName(window) : "is not there",
				    moved ? object_getClassName(moved) : "neither", (unsigned long)copies.count);
				close(fd);
			}
		}
		if (moved == nil) {
			return;
		}
		last = 0;
		link = [CADisplayLink displayLinkWithTarget:self selector:@selector(frame:)];
		link.preferredFrameRateRange = CAFrameRateRangeMake(60, 120, 120);
		[link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
	}
}

- (void)put
{
	CATransform3D t = CATransform3DIdentity;

	if (size > 0.0005) {
		const double x = shown[0], y = shown[1];

		t.m34 = -1.0 / 1100;
		t = CATransform3DTranslate(t, x * SHIFT_X * size, y * SHIFT_Y * size, 0);
		t = CATransform3DRotate(t, x * TILT * size, 0, 1, 0);
		t = CATransform3DRotate(t, -y * TILT * size, 1, 0, 0);
		t = CATransform3DScale(t, 1 + LARGER * size, 1 + LARGER * size, 1);
	}
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	moved.transform = t;
	for (CALayer *copy in copies) {
		copy.transform = t;
	}
	[CATransaction commit];
}

- (void)frame:(CADisplayLink *)from
{
	const double now = from.targetTimestamp, dt = last > 0 ? fmin(now - last, 0.05) : 0;
	const BOOL on = lock_screen_shows();
	struct hakios_motion m;
	size_t length = sizeof(m);
	double rate[2] = { 0, 0 }, change = 0;

	last = now;
	if (dt == 0) {
		return;
	}
	if (on && sysctlbyname("kern.hakios.motion_turn", &m, &length, NULL, 0) == 0 && length == sizeof(m) &&
	    m.version == HAKIOS_MOTION_VERSION) {
		const struct hakios_motion_sample *g = &m.sample[HAKIOS_MOTION_GYRO];
		float w[3];

		memcpy(w, g->v, sizeof(w));
		if (g->time != gyro_time) {
			gyro_time = g->time;
			told_at = now;
		}
		if (now - told_at < 0.1) {      /* (a sample that is old says nothing) */
			rate[0] = w[1];         /* about the phone's height: left and right */
			rate[1] = w[0];         /* about its width: up and down */
		}
	}
	for (int i = 0; i < 2; i++) {
		if (fabs(rate[i]) < 0.02) {
			rate[i] = 0;            /* (what a gyroscope at rest says) */
		}
		turn[i] = (turn[i] + rate[i] * dt) * exp(-dt / TAU);
		turn[i] = fmax(-2 * TURN_MOST, fmin(2 * TURN_MOST, turn[i]));

		const double to = -tanh(turn[i] / TURN_MOST), step = (to - shown[i]) * (1 - exp(-dt / SMOOTH));

		shown[i] += step;
		change = fmax(change, fabs(step));
	}
	const double grow = ((on ? 1 : 0) - size) * (1 - exp(-dt / EASE * 3));

	size += grow;
	if (!on && size < 0.002) {
		size = shown[0] = shown[1] = turn[0] = turn[1] = 0;
		[self put];
		[link invalidate];
		link = nil;
		copies = nil;
		return;
	}
	if (change > 0.0008 || fabs(grow) > 0.0004) {   /* (a hundredth of a point) */
		[self put];
	}
}

@end

__attribute__((constructor)) static void
tilt_start(void)
{
	size_t length = sizeof(tilt_args) - 1;

	if (sysctlbyname("kern.bootargs", tilt_args, &length, NULL, 0) == 0 && strstr(tilt_args, "tilt=0") != NULL) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		HakiosTilt *tilt = [HakiosTilt new];

		[NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer __unused) {
			[tilt look];
		}];
	});
}
