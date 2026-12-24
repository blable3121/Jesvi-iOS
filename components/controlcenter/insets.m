/*
 * libhakios-cc.dylib, in SpringBoard: the pages of Control Center swiped without working out every tile's margins anew.
 *
 * Control Center sets the transform of each tile at every step of a swipe between its pages. UIKit answers a changed
 * transform by having the view controller of the view ask for its margins again (the safe area of its window's scene, what
 * its ancestors leave it, the margin for its width), 15 % of all that SpringBoard's main thread did in the turns that
 * came too late for their picture. A tile is a card in the middle of the screen: its margins are worked out when it is
 * laid out, and being scaled for a moment changes nothing of them. So inside Control Center's window that one step
 * of a changed transform is left out. Boot-arg cc_insets=1: UIKit as it is.
 */
#import <Foundation/Foundation.h>
#include <CoreGraphics/CGAffineTransform.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <string.h>
#include <sys/sysctl.h>

static void (*changed_was)(id self, SEL sel, CGAffineTransform *before);
static void (*insets_was)(id self, SEL sel);
static Class window_class;
static int changing;                    /* (the main thread's alone) */

static void
changed(id self, SEL sel, CGAffineTransform *before)
{
	const int main = [NSThread isMainThread];

	changing += main;
	changed_was(self, sel, before);
	changing -= main;
}

static void
insets(id self, SEL sel)
{
	if (changing != 0 && [NSThread isMainThread] && object_getClass(((id (*)(id, SEL))objc_msgSend)(self, @selector(window))) == window_class) {
		return;
	}
	insets_was(self, sel);
}

__attribute__((constructor)) static void
start(void)
{
	static char args[1024];
	size_t length = sizeof(args) - 1;
	Class view = objc_getClass("UIView");
	Method change = class_getInstanceMethod(view, sel_registerName("_didChangeTransformFromPreviousTransform:"));
	Method inset = class_getInstanceMethod(view, sel_registerName("_updateEmbeddedViewControllerContentOverlayInsetsIfNecessary"));

	window_class = objc_getClass("SBControlCenterWindow");
	if ((sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0 && strstr(args, "cc_insets=1") != NULL) || change == NULL || inset == NULL ||
	    window_class == Nil) {
		return;
	}
	/* (what the first one is given: a transform by value, a structure of six doubles, so by its address in x2 -- passed on as it came) */
	changed_was = (void *)method_setImplementation(change, (IMP)changed);
	insets_was = (void *)method_setImplementation(inset, (IMP)insets);
}
