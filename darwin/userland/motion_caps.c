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
 * compared first: another build of the cache is left alone. Boot-arg motion_caps=1: left as it is.
 * After the iOS 16 port of the Galaxy S20 (blable3121/Jesvi-iOS, userland/src/inject_location.c).
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach_time.h>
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

extern const void *_dyld_get_shared_cache_range(size_t *length);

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
	int fd;

	/* (an application without CoreMotion: nothing to do, and its functions are not to be called) */
	if (length == 0 || dlopen("/System/Library/Frameworks/CoreMotion.framework/CoreMotion", RTLD_NOLOAD | RTLD_LAZY) == NULL ||
	    memcmp((const void *)(CAPS_FUNCTION + slide), code, sizeof(code)) != 0) {
		return;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "motion_caps=1") != NULL) {
		return;
	}
	began = mach_absolute_time();
	/* (not from the constructor: CoreMotion has not been started yet then, and the function ends the program) */
	was = ((uint64_t (*)(void))(CAPS_FUNCTION + slide))();
	*word = was & ~CAPS_PROCESSOR;
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		dprintf(fd, "hakios: CoreMotion in %s: capabilities %#llx, now %#llx, %llu us\n", getprogname(), was, *word,
		    (mach_absolute_time() - began) / 26);
		close(fd);
	}
}

__attribute__((constructor)) static void
motion_caps_start(void)
{
	dispatch_async_f(dispatch_get_main_queue(), NULL, motion_caps);
}
