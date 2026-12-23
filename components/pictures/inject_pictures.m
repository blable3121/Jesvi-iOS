/*
 * A picture an app has for a wide-color display alone.  iPhones all have one since the 7, so some of the system's apps
 * carry a few of their pictures in that form only (Journal's, for an empty journal, is one: it stops when it is not
 * found).  This display is told to iOS as a plain one, and then CoreUI finds nothing: ask it once more, for the other.
 */
#define SAY_WHO "pictures"
#include "../objc_replace.h"

#define PLAIN                   0
#define WIDE                    1

typedef id (*key_for)(id, SEL, id, double, long, unsigned long, long, long, long, long, unsigned long, unsigned long,
    id, id, id, SEL, id);
static key_for old_key_for;

static id
new_key_for(id self, SEL which, id name, double scale, long idiom, unsigned long subtype, long gamut, long direction,
    long width, long height, unsigned long memory, unsigned long graphics, id graphics_order, id subtype_order,
    id locale, SEL first, id adjust)
{
	id key = old_key_for(self, which, name, scale, idiom, subtype, gamut, direction, width, height, memory, graphics,
	    graphics_order, subtype_order, locale, first, adjust);

	if (key == nil && gamut == PLAIN) {
		key = old_key_for(self, which, name, scale, idiom, subtype, WIDE, direction, width, height, memory, graphics,
		    graphics_order, subtype_order, locale, first, adjust);
	}
	return key;
}

__attribute__((constructor)) static void
start(void)
{
	static const struct method lookup[] = {
		{ "_resolvedRenditionKeyForName:scaleFactor:deviceIdiom:deviceSubtype:displayGamut:layoutDirection:"
		  "sizeClassHorizontal:sizeClassVertical:memoryClass:graphicsClass:graphicsFallBackOrder:"
		  "deviceSubtypeFallBackOrder:locale:withBaseKeySelector:adjustRenditionKeyWithBlock:",
		  "@@dqQqqqqQQ@@@:@", (IMP)new_key_for, &old_key_for },
	};
	Class class = objc_getClass("CUICatalog");

	if (class != Nil) {
		(void)replace(class, lookup, 1);
	}
}
