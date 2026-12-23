/*
 * bug_probe files | images BUNDLE NAME... | gallery [new] : what an application's crash hangs on, asked from outside it.
 *
 *   files    DesktopServices' idea of the start volume (the Files application's "On My iPhone" stands on it): the error its
 *            volume record is made with, and the properties of "/" and of the data volume it asks CoreFoundation for
 *   images   UIImage's answer for pictures of an application's own catalogue
 *   gallery  the pictures PosterBoard keeps of the wallpapers one can add; "new": its index put aside, so that it draws them again
 *
 * Each question is asked in a process of its own: a crash is an answer too. The addresses are build 24B119's.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void
apart(const char *what, void (^ask)(void))
{
	int status = 0;
	pid_t child;

	fflush(stdout);
	if ((child = fork()) == 0) {
		alarm(20);
		ask();
		fflush(stdout);
		_exit(0);
	}
	waitpid(child, &status, 0);
	if (status != 0) {
		printf("bug_probe: %s: ended by %d (code %d)\n", what, WTERMSIG(status), WEXITSTATUS(status));
	}
	fflush(stdout);
}

static void
properties(const char *path)
{
	NSArray *keys = @[NSURLVolumeIdentifierKey, NSURLVolumeURLKey, NSURLIsVolumeKey, NSURLVolumeUUIDStringKey, NSURLVolumeNameKey,
	    NSURLNameKey, NSURLIsDirectoryKey, NSURLFileResourceIdentifierKey, NSURLParentDirectoryURLKey, NSURLVolumeIsReadOnlyKey,
	    NSURLVolumeIsLocalKey, NSURLVolumeTotalCapacityKey, NSURLVolumeCreationDateKey, NSURLContentModificationDateKey, NSURLCreationDateKey,
	    NSURLFileSecurityKey, NSURLTypeIdentifierKey, NSURLVolumeLocalizedFormatDescriptionKey, NSURLLocalizedNameKey];
	NSURL *url = [NSURL fileURLWithPath:@(path) isDirectory:YES];
	struct statfs f;

	if (statfs(path, &f) == 0) {
		printf("bug_probe: statfs %s: on %s from %s, %s, flags %#x, fsid %x:%x\n", path, f.f_mntonname, f.f_mntfromname, f.f_fstypename,
		    f.f_flags, f.f_fsid.val[0], f.f_fsid.val[1]);
	}
	for (NSString *key in keys) {
		NSError *error = nil;
		id value = nil;
		BOOL ok = [url getResourceValue:&value forKey:key error:&error];

		if (!ok || value == nil) {
			printf("bug_probe: %s: %s: %s %s\n", path, key.UTF8String, ok ? "nil" : "FAILS", error ? error.description.UTF8String : "");
		}
	}
}

/* CoreFoundation's flags of a volume, one after the other: DesktopServices asks for 0x2323ca00000002cf at once and has none if one fails. */
static void
volume_flags(const char *path)
{
	Boolean (*get)(CFURLRef, uint64_t, uint64_t *, CFErrorRef *) =
	    (Boolean (*)(CFURLRef, uint64_t, uint64_t *, CFErrorRef *))dlsym(RTLD_DEFAULT, "_CFURLGetVolumePropertyFlags");
	CFURLRef url = (__bridge CFURLRef)[NSURL fileURLWithPath:@(path) isDirectory:YES];
	const uint64_t all = 0x2323ca00000002cfULL;

	for (int bit = -1; get != NULL && bit < 64; bit++) {
		const uint64_t ask = bit < 0 ? all : 1ULL << bit;
		uint64_t flags = 0;
		CFErrorRef error = NULL;

		if ((all & ask) == 0) {
			continue;
		}
		if (!get(url, ask, &flags, &error)) {
			printf("bug_probe: %s: volume flags %#llx FAIL: %s\n", path, ask, error ? [(__bridge NSError *)error description].UTF8String : "?");
		} else if (bit < 0) {
			printf("bug_probe: %s: volume flags %#llx\n", path, flags);
		}
	}
	if (get == NULL) {
		printf("bug_probe: no _CFURLGetVolumePropertyFlags\n");
	}
}

static void
files(void)
{
	apart("the volume flags of /", ^{ volume_flags("/"); });
	apart("the volume flags of the data volume", ^{ volume_flags("/private/var"); });
	apart("properties of /", ^{ properties("/"); });
	apart("properties of the data volume", ^{ properties("/private/var/mobile"); });
	apart("DesktopServices", ^{
		void *h = dlopen("/System/Library/PrivateFrameworks/DesktopServicesPriv.framework/DesktopServicesPriv", RTLD_NOW);
		Class node = objc_getClass("FINode");
		IMP known = node ? class_getMethodImplementation(object_getClass(node), sel_registerName("fiNodeFromURL:")) : NULL;
		intptr_t slide = (intptr_t)((uintptr_t)known & 0x7fffffffffUL) - 0x21167cc28;
		void *volume[2] = { NULL, NULL };
		uintptr_t add = 0x21163d248 + (uintptr_t)slide;

		if (h == NULL || known == NULL || *(uint32_t *)add != 0xd503237f) {
			printf("bug_probe: DesktopServices is not there, or is another build's (%s)\n", h ? "loaded" : dlerror());
			return;
		}
		for (int i = 0; i < 2; i++) {
			access(i == 0 ? "/ask-the-volume-of-root" : "/ask-the-volume-of-var", F_OK);    /* (a mark in a trace of its system calls) */
			CFURLRef url = (__bridge CFURLRef)[NSURL fileURLWithPath:i == 0 ? @"/" : @"/private/var" isDirectory:YES];
			int error = ((int (*)(CFURLRef, uint32_t, void **))add)(url, 0, volume);

			printf("bug_probe: the volume of %s: error %d, record %p\n", i == 0 ? "/" : "/private/var", error, volume[0]);
			fflush(stdout);
		}
		id n = ((id (*)(id, SEL, id))objc_msgSend)(node, sel_registerName("fiNodeFromURL:"), [NSURL fileURLWithPath:@"/private/var/mobile"]);
		printf("bug_probe: a node for the home: %s\n", [n description].UTF8String ?: "nil");
	});
}

static void
images(NSString *path, NSArray<NSString *> *names)
{
	apart("UIKit", ^{
		void *h = dlopen("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore", RTLD_NOW);
		Class image = objc_getClass("UIImage");
		NSBundle *bundle = [NSBundle bundleWithPath:path];

		if (h == NULL || image == Nil || bundle == nil) {
			printf("bug_probe: no UIKit or no bundle (%s)\n", h ? "loaded" : dlerror());
			return;
		}
		for (NSString *name in names) {
			id is = ((id (*)(id, SEL, id, id, id))objc_msgSend)(image, sel_registerName("imageNamed:inBundle:compatibleWithTraitCollection:"),
			    name, bundle, nil);

			printf("bug_probe: %s: %s\n", name.UTF8String, is ? [is description].UTF8String : "NIL");
			fflush(stdout);
		}
	});
}

/* A picture of the gallery: its size, its first bytes, and how bright it is where. */
static void
looked_at(NSString *path, NSString *name, unsigned long long size)
{
	typedef void *(*source_of)(CFURLRef, CFDictionaryRef);
	typedef CGImageRef (*picture_of)(void *, size_t, CFDictionaryRef);
	void *library = dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_NOW);
	source_of from = (source_of)dlsym(library, "CGImageSourceCreateWithURL");
	picture_of picture = (picture_of)dlsym(library, "CGImageSourceCreateImageAtIndex");
	uint8_t pixels[4 * 4 * 4] = { 0 }, first[8] = { 0 };
	FILE *file = fopen(path.fileSystemRepresentation, "rb");
	char what[160] = "no picture";
	void *source;
	CGImageRef image;

	if (file != NULL) {
		(void)fread(first, 1, sizeof(first), file);
		fclose(file);
	}
	if (from != NULL && picture != NULL && (source = from((__bridge CFURLRef)[NSURL fileURLWithPath:path], NULL)) != NULL &&
	    (image = picture(source, 0, NULL)) != NULL) {
		CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
		CGContextRef to = CGBitmapContextCreate(pixels, 4, 4, 8, 16, space, kCGImageAlphaPremultipliedLast);

		CGContextDrawImage(to, CGRectMake(0, 0, 4, 4), image);
		snprintf(what, sizeof(what), "%zux%zu, %zu bits; %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x", CGImageGetWidth(image),
		    CGImageGetHeight(image), CGImageGetBitsPerComponent(image), pixels[4], pixels[5], pixels[6], pixels[7], pixels[24], pixels[25],
		    pixels[26], pixels[27], pixels[52], pixels[53], pixels[54], pixels[55]);
	}
	if (size != 0) {
		printf("bug_probe: %7llu %.4s %s: %s\n", size, (const char *)first + (first[0] == 0 ? 4 : 0), what,
		    [name substringFromIndex:name.length > 110 ? name.length - 110 : 0].UTF8String);
	}
}

static void
gallery(bool anew)
{
	static const char *const at = "/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore";
	NSDirectoryEnumerator *all = [NSFileManager.defaultManager enumeratorAtPath:@(at)];
	unsigned files = 0, small = 0, said = 0;
	unsigned long long bytes = 0;

	for (NSString *name in all) {
		if (![name.pathComponents.lastObject containsString:@"gallery"] && ![name containsString:@"gallery/"]) {
			continue;
		}
		const unsigned long long size = all.fileAttributes.fileSize;

		files++;
		bytes += size;
		small += size < 8192;
		if (said++ < 200) {
			looked_at([@(at) stringByAppendingPathComponent:name], name, size);
		}
		if (anew && [name hasSuffix:@"gallery-index.json"]) {
			NSString *from = [@(at) stringByAppendingPathComponent:name], *to = [from stringByAppendingString:@".old"];

			unlink(to.fileSystemRepresentation);
			printf("bug_probe: put aside: %s\n", rename(from.fileSystemRepresentation, to.fileSystemRepresentation) == 0 ? "yes" : strerror(errno));
		}
	}
	printf("bug_probe: gallery: %u files, %llu bytes, %u of them under 8 KB\n", files, bytes, small);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc > 1 && strcmp(argv[1], "files") == 0) {
			files();
		} else if (argc > 3 && strcmp(argv[1], "images") == 0) {
			NSMutableArray *names = [NSMutableArray array];

			for (int i = 3; i < argc; i++) {
				[names addObject:@(argv[i])];
			}
			images(@(argv[2]), names);
		} else if (argc > 1 && strcmp(argv[1], "gallery") == 0) {
			gallery(argc > 2 && strcmp(argv[2], "new") == 0);
		} else {
			printf("bug_probe files | images BUNDLE NAME... | gallery [new]\n");
		}
	}
	return 0;
}
