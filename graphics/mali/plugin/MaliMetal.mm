// SPDX-License-Identifier: MIT
/*
 * MaliMetal.bundle: the Metal driver of a phone with a Mali-G77 (HakiosMali, drivers/iokit/BoardMali.cpp). Metal.framework
 * loads the bundle the accelerator service names and makes a HakiosMaliDevice in every process that asks for a device;
 * -initWithAcceleratorPort: hands back the front end's (tools/ios27/metal2/NativeBridgeMetalFrontend.mm), which calls
 * mali-metal, linked in, which speaks to the kernel. Made from Scion's HotMetal2.mm, less its second driver.
 *
 * Log: /private/var/log/mali-metal.log where that file exists already (touch it, mode 666, to have one), and the console
 * for the window server. Switches: KEY=VALUE lines of /private/var/local/mali-metal.env, put into the environment before
 * the device opens.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <initializer_list>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "NativeBridgeMetalFrontend.h"
#include "NativeMetalDispatch.h"

#define CACHES  "/private/var/db/mali-metal-cache"      /* compiled pipelines: root's, 1777, a directory a user (root26-darwin.sh) */
#define LOG     "/private/var/log/mali-metal.log"
#define SWITCHES "/private/var/local/mali-metal.env"

/* one line of ours (the front end's name for it): the window server's on the console, another program's first ones among
 * what it says itself (launchd puts that into the kernel's log) */
extern "C" void sm2_logs(const char *s)
{
	static int console, file, most;
	static _Atomic int said;
	static dispatch_once_t once;
	char line[700];

	dispatch_once(&once, ^{
		console = strcmp(getprogname(), "backboardd") == 0 ? open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC) : STDERR_FILENO;
		file = open(LOG, O_WRONLY | O_APPEND | O_CLOEXEC);
		const char *journal = getenv("MM_JOURNAL"); /* (every pipeline of every process is asked for) */
		most = (journal && *journal == '1') || getenv("MM_TEXTURE_PROBE") ? INT_MAX : 60;
	});
	int n = snprintf(line, sizeof(line), "Mali[%d %s]: %s\n", getpid(), getprogname(), s);
	if (n >= (int)sizeof(line)) {
		n = (int)sizeof(line) - 1;
		line[n - 1] = '\n';
	}
	if (console >= 0 && (console != STDERR_FILENO || said++ < most))
		write(console, line, (size_t)n);
	if (file >= 0)
		write(file, line, (size_t)n);
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
	char line[600];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	sm2_logs(line);
}

/* The GPU does not see the CPU's caches: libSystem's own does nothing, this one writes back and drops the lines */
extern "C" void sys_dcache_flush(void *start, size_t length)
{
	const uintptr_t end = (uintptr_t)start + length;

	for (uintptr_t line = (uintptr_t)start & ~(uintptr_t)63; line < end; line += 64)
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* What Metal finds wrong in a program's calls ends the program by default, and frameworks with kernels for Apple's GPUs
 * alone do such calls on every other: said in the log instead (5) */
__attribute__((constructor)) static void soft_errors(void)
{
	auto set = (void (*)(unsigned, unsigned))dlsym(RTLD_DEFAULT, "MTLFailureTypeSetErrorModeType");

	for (unsigned type = 0; set && type < 5; type++)
		set(type, 5);
}

/* A selector the front end has no method for (it then throws as any object does): once each */
static void missing(const char *cls, const char *sel)
{
	static NSMutableSet *said;
	static dispatch_once_t once;

	dispatch_once(&once, ^{ said = [NSMutableSet new]; });
	NSString *which = [NSString stringWithFormat:@"%s %s", cls, sel];
	@synchronized(said) {
		if ([said containsObject:which])
			return;
		[said addObject:which];
	}
	say("MISSING %s -%s", cls, sel);
}

static NSError *not_here(NSString *what)
{
	return [NSError errorWithDomain:@"MaliMetal" code:1
			       userInfo:@{ NSLocalizedDescriptionKey : [what stringByAppendingString:@" are not supported"] }];
}

@interface NBDeviceMethods : NSObject
@end
@interface NBDeviceMethods (MaliMetal)
@end
/*
 * What Metal's own _MTLDevice would do with these ends in calls on our objects that they do not have: refused, as Metal
 * lets a device refuse. QuartzCore's pipeline archive is code for Apple's GPUs: it then makes its pipelines itself.
 */
@implementation NBDeviceMethods (MaliMetal)
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	if (error)
		*error = not_here(@"pipeline libraries");
	return nil;
}
- (id)newLibraryWithStitchedDescriptor:(id)descriptor error:(NSError **)error
{
	if (error)
		*error = not_here(@"stitched libraries");
	return nil;
}
- (void)newLibraryWithStitchedDescriptor:(id)descriptor completionHandler:(void (^)(id, NSError *))handler
{
	if (handler)
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ handler(nil, not_here(@"stitched libraries")); });
}
- (id)newLibraryWithStitchedDescriptorSPI:(id)descriptor error:(NSError **)error
{
	return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}
- (void)newLibraryWithStitchedDescriptorSPI:(id)descriptor completionHandler:(void (^)(id, NSError *))handler
{
	[self newLibraryWithStitchedDescriptor:descriptor completionHandler:handler];
}
- (id)newDynamicLibrary:(id)library error:(NSError **)error
{
	if (error)
		*error = not_here(@"dynamic libraries");
	return nil;
}
- (id)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error
{
	return [self newDynamicLibrary:nil error:error];
}
/*
 * Metal's own -newArgumentEncoderWithArguments:structType: asks for a layout, then for an encoder of it. No layout, no
 * encoder: nil to who asked. (Without the second, nobody answered -newIndirectArgumentEncoderWithLayout: and the weather's
 * wallpaper, whose particles are VFX, ended by it 24 times in the first minute.)
 */
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)type
{
	return nil;
}
- (id)newArgumentEncoderWithLayout:(id)layout
{
	return nil;
}
- (id)newIndirectArgumentEncoderWithLayout:(id)layout
{
	return nil;
}
@end

/* A directory of this user's alone, made if it is not there; one somebody else made there first is not taken */
static bool own_directory(const char *path)
{
	struct stat st;

	mkdir(path, 0700);
	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 022) == 0 &&
	       access(path, W_OK | X_OK) == 0;
}

/* Where the compiled pipelines are kept: beside every other program's of the user, or (a sandboxed one) in its own caches */
static bool cache_directory(char *path, size_t size)
{
	char caches[256];

	snprintf(path, size, CACHES "/%u", (unsigned)geteuid());
	if (own_directory(path))
		return true;
	if (confstr(_CS_DARWIN_USER_CACHE_DIR, caches, sizeof(caches))) {
		snprintf(path, size, "%smali-metal", caches);
		if (own_directory(path))
			return true;
	}
	return false;
}

static void switches(void)
{
	static const char *const ours[][2] = {
		{ "MM_DEPTH", "1" }, { "MM_MSAA", "1" }, { "MM_VISIBLE", "1" },	/* depth, 4 samples, visible functions */
		{ "MM_LAZY_HEAP", "1" }, { "MM_IDLE_HEAP", "1" },		/* no tiler heap before the first pass, nor when idle */
		{ "SWEET_MTL2_DEXR", "1" },					/* extended-range colours, held as half floats */
		{ "SWEET_MTL2_KERNEL_LIBS", "*" }, { "SWEET_MTL2_COMPILE_POLICY", "1" },
	};
	FILE *file = fopen(SWITCHES, "re");
	char line[256];

	while (file && fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\r\n")] = 0;
		char *value = strchr(line, '=');
		if (line[0] != '#' && value) {
			*value++ = 0;
			setenv(line, value, 1);
			say("switch %s=%s", line, value);
		}
	}
	if (file)
		fclose(file);
	/* and one start's own: those among the kernel's boot arguments (MM_AFBC=0) */
	char args[1024] = "", *rest = args;
	size_t length = sizeof(args) - 1;
	sysctlbyname("kern.bootargs", args, &length, NULL, 0);
	while (char *arg = strsep(&rest, " ")) {
		/* (MM_: this driver's own; CA_: CoreAnimation's, CA_LOG_TRIPLE_BUFFERING=1 ...) */
		char *value = strncmp(arg, "MM_", 3) == 0 || strncmp(arg, "CA_", 3) == 0 ? strchr(arg, '=') : NULL;
		if (value) {
			*value++ = 0;
			setenv(arg, value, 1);
			say("switch %s=%s, from the boot arguments", arg, value);
		}
	}
	for (auto &o : ours)
		setenv(o[0], o[1], 0);
	/* plain rows: what the display and other programs read are not Apple's compressed or ten-bit pictures */
	setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
	for (CFStringRef key : { CFSTR("CAEnableFramebufferCompression"), CFSTR("CAEnableIOSurfaceCompression"), CFSTR("CAEnableDeepFramebuffer") })
		CFPreferencesSetAppValue(key, kCFBooleanFalse, kCFPreferencesCurrentApplication);
}

static id open_device(io_service_t service)
{
	const double start = CFAbsoluteTimeGetCurrent();
	char cache[300];
	uint64_t entry = 0;
	id device = nil;

	switches();
	const bool kept = cache_directory(cache, sizeof(cache));
	IORegistryEntryGetRegistryEntryID(service, &entry);
	@try {
		device = native_bridge_metal_open("hakios", kept ? cache : NULL, entry, missing);
	} @catch (NSException *e) {
		say("exception: %s", e.reason.UTF8String);
	}
	say("%s in %.0f ms, pipelines kept in %s%s%s", device ? [[device name] UTF8String] : "NO DEVICE",
	    (CFAbsoluteTimeGetCurrent() - start) * 1000, kept ? cache : "memory only", device ? "" : ": ", device ? "" : nmb_last_error());
	/* the window server's own picture stays in eight bits a colour; every other program may draw in extended range */
	if (device && strcmp(getprogname(), "backboardd") != 0)
		class_replaceMethod(object_getClass(device), sel_registerName("supportsExtendedXR10Formats"),
				    imp_implementationWithBlock(^BOOL(id) { return YES; }), "B16@0:8");
	return device;
}

@interface _MTLDevice : NSObject
@end

@interface HakiosMaliDevice : _MTLDevice
@end
@implementation HakiosMaliDevice
- (id)initWithAcceleratorPort:(io_service_t)service
{
	static id device;
	static dispatch_once_t once;

	/* (this object is let go for the front end's: made whole first, so that _MTLDevice's -dealloc has what it releases) */
	if (!(self = [super init]))
		return nil;
	dispatch_once(&once, ^{ device = open_device(service); });
	return device;
}
@end
