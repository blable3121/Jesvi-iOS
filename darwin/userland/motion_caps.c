/*
 * libhakios-motion.dylib: CMMotionManager's device motion in the application etc/inject.conf gives it to. CoreMotion keeps a table of what each iPhone's motion hardware does, CLPlatformInfo::motionCaps(),
 * and with these of its bits an application takes attitude and gravity ready made from the sensor processor's HID
 * service, in its own process:
 *     4  accelerometer and gyroscope (mode 3)         5  with the magnetometer (modes 7 and 15)
 *     6  the compass (CLCompass7)                    7  accelerometer and gyroscope, always on
 *     9  gyroscope alone (mode 2)
 * There is no such processor here. The application said "[FastPath] Failed to open because of null service ref" and the
 * Compass's dial stayed at north. Without them CoreMotion mixes the sensors itself, as on iPhones before there was one.
 * (locationd has the table too: components/location/inject_locationd_gnss.c, fusion6 to gyroonly3.)
 *
 * The word is computed once (dispatch_once) and lies in the shared cache's data, this process's copy. It is computed
 * here, by CoreMotion's own function, before the application asks, and the bits are taken away. The code around it is
 * compared first: another build of the cache is left alone. Boot-arg motion_caps=1: left as it is; motion_say=1: what
 * the application is given is said on the console, once a second (a motion counts from the flag at 131 on; the
 * magnetometer's calibration at 76, the heading at 84 as CMDeviceMotion reads them).
 *
 * A field that the sensor hub corrects itself is given to CoreMotion as calibrated by hand (CompassManualCalibration,
 * inject_locationd_gnss.c, 10). Its compass then says level 1 of it, always, and the mixer turns to north only from
 * level 3 on (CLSensorFusion9AxisMekf::feedCompassData): the Compass showed 0 degrees whatever the hub said. So level 3
 * is what a calibration by hand gives here, as the hub says 3 of 3 of its field: one word of the calculator's start.
 * After the iOS 16 port of the Galaxy S20 (blable3121/Jesvi-iOS, userland/src/inject_location.c).
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CACHE_BASE      0x180000000UL
#define CAPS_FUNCTION   0x1a87535bcUL   /* CLPlatformInfo::motionCaps(): the word in x0 */
#define CAPS_ONCE       0x1ee1597b8UL
#define CAPS_WORD       0x1ee1597c0UL
#define CAPS_PROCESSOR  (1ULL << 4 | 1ULL << 5 | 1ULL << 6 | 1ULL << 7 | 1ULL << 9)

#define BY_HAND_LEVEL   0x1a88e65acUL   /* CLCompassCalculator's constructor: the level of a calibration by hand */

extern const void *_dyld_get_shared_cache_range(size_t *length);

static IMP motion_was, started_was;
static unsigned int motions, asked, asked_yes;

static void
motion_said(const char *what, const uint8_t *m)
{
	static double last;
	double at, words[4];
	float f[9];
	int level, fd;

	memcpy(&at, m, sizeof(at));
	if (at - last < 1 && at >= last) {
		return;
	}
	last = at;
	memcpy(words, m + 8, sizeof(words));
	memcpy(f, m + 40, sizeof(f));
	memcpy(&level, m + 76, sizeof(level));
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
		return;
	}
	dprintf(fd, "hakios: motion %s (%u came, asked %u, %u good): at %.3f q %.3f %.3f %.3f %.3f level %d started %u |", what, motions,
	    asked, asked_yes, at, words[0], words[1], words[2], words[3], level, m[131]);
	for (unsigned int i = 40; i < 136; i += 4) {
		float x;

		memcpy(&x, m + i, sizeof(x));
		dprintf(fd, " %.3g", (double)x);
	}
	dprintf(fd, " | %02x %02x %02x %02x %02x %02x %02x %02x\n", m[128], m[129], m[130], m[131], m[132], m[133], m[134], m[135]);
	close(fd);
}

static void
motion_came(id self, SEL name, const uint8_t *motion)
{
	motions++;
	motion_said("came", motion);
	((void (*)(id, SEL, const uint8_t *))motion_was)(self, name, motion);
}

static BOOL
motion_started(id self, SEL name, const uint8_t *motion)
{
	const BOOL yes = ((BOOL (*)(id, SEL, const uint8_t *))started_was)(self, name, motion);

	asked++;
	asked_yes += yes;
	motion_said(yes ? "asked, good" : "asked, not started", motion);
	return yes;
}

static void
motion_say(void)
{
	Class manager = objc_getClass("CMMotionManager");
	Method came = class_getInstanceMethod(manager, sel_registerName("onDeviceMotion:"));
	Method started = class_getClassMethod(manager, sel_registerName("deviceMotionInitialized:"));

	if (came != NULL && started != NULL) {
		motion_was = method_setImplementation(came, (IMP)motion_came);
		started_was = method_setImplementation(started, (IMP)motion_started);
	}
}

/* mov w8,#1; str w8,[x19,#1364] -> mov w8,#3 */
static int
by_hand_is_level_3(uintptr_t slide)
{
	uint32_t *const at = (uint32_t *)(BY_HAND_LEVEL + slide);
	const vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);

	if (at[0] != 0x52800028 || at[1] != 0xb9055668 ||
	    vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return 0;
	}
	at[0] = 0x52800068;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(at[0]));
	return 1;
}

static void
motion_caps(void *unused __attribute__((unused)))
{
	static const uint32_t code[9] = { 0xd022d028, 0xf943dd08, 0xb100051f, 0x540000c1, 0xd022d028, 0x911c4508, 0xf84af100,
		0x39400101, 0xd65f03c0 };
	char args[1024] = "";
	size_t size = sizeof(args) - 1, length = 0;
	const uintptr_t slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	volatile uint64_t *const word = (volatile uint64_t *)(CAPS_WORD + slide);
	uint64_t was, began;
	int fd, level;

	/* (an application without CoreMotion: nothing to do, and its functions are not to be called) */
	if (length == 0 || dlopen("/System/Library/Frameworks/CoreMotion.framework/CoreMotion", RTLD_NOLOAD | RTLD_LAZY) == NULL ||
	    memcmp((const void *)(CAPS_FUNCTION + slide), code, sizeof(code)) != 0) {
		return;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		args[0] = 0;
	}
	if (strstr(args, "motion_say=1") != NULL) {
		motion_say();
	}
	if (strstr(args, "motion_caps=1") != NULL) {
		return;
	}
	began = mach_absolute_time();
	/* (not from the constructor: CoreMotion has not been started yet then, and the function ends the program) */
	was = ((uint64_t (*)(void))(CAPS_FUNCTION + slide))();
	*word = was & ~CAPS_PROCESSOR;
	level = by_hand_is_level_3(slide);
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		dprintf(fd, "hakios: CoreMotion in %s: capabilities %#llx, now %#llx, calibrated by hand %s, %llu us\n", getprogname(), was, *word,
		    level ? "is level 3" : "left as it is", (mach_absolute_time() - began) / 26);
		close(fd);
	}
}

__attribute__((constructor)) static void
motion_caps_start(void)
{
	dispatch_async_f(dispatch_get_main_queue(), NULL, motion_caps);
}
