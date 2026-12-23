/*
 * bug_probe files | images BUNDLE NAME... : what an application's crash hangs on, asked from outside it.
 *
 *   files    DesktopServices' idea of the start volume (the Files application's "On My iPhone" stands on it): the error its
 *            volume record is made with, and the properties of "/" and of the data volume it asks CoreFoundation for
 *   images   UIImage's answer for pictures of an application's own catalogue, and CoreUI's
 *
 * Each question is asked in a process of its own: a crash is an answer too. The addresses are build 24B119's.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/mount.h>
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

static void
files(void)
{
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
	apart("CoreUI", ^{
		dlopen("/System/Library/PrivateFrameworks/CoreUI.framework/CoreUI", RTLD_NOW);
		id made = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("CUICatalog"), sel_registerName("alloc"));
		NSError *error = nil;
		id catalog = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(made, sel_registerName("initWithURL:error:"),
		    [NSURL fileURLWithPath:[path stringByAppendingPathComponent:@"Assets.car"]], &error);

		printf("bug_probe: catalogue %s %s\n", catalog ? "open" : "NOT OPEN", error ? error.description.UTF8String : "");
		for (NSString *name in names) {
			__block int n = 0;

			((void (*)(id, SEL, id, id))objc_msgSend)(catalog, sel_registerName("enumerateNamedLookupsWithName:usingBlock:") , name, ^(id lookup) {
				if (n++ < 6) {
					printf("bug_probe: %s: %s\n", name.UTF8String, [lookup description].UTF8String);
				}
			});
		}
	});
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
		} else {
			printf("bug_probe files | images BUNDLE NAME...\n");
		}
	}
	return 0;
}
