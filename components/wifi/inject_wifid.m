/*
 * In wifid: the networks it knows, over a restart.
 *
 * Darwin 27 keeps them in a CWFKeyValueStore (CoreWiFi) of type 4: a preferences domain, com.apple.wifi.known-networks, with
 * a file protection class. On this port no file of that domain came to be (com.apple.wifi.plist, written next to it without a
 * class, does): after a restart the list was empty, and with it Auto-Join had nothing to look for. The passwords are the
 * keychain's and were there, so that a tap on the network was enough. Whatever wifid puts into that store is mirrored in a file
 * of our own, and what the store has lost is given back (known_list.m).
 *
 * And what Auto-Join decides is said, one line each, with the reason CoreWiFi has for it: never a network's name.
 */
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <errno.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/stat.h>

#import "known_list.h"

#define STORE_KNOWN     4       /* CWFKeyValueStore's type for the list of known networks */
#define LIST_FILE       @"/private/var/preferences/hakios.known-networks.plist"
#define SYSTEM_FILE     "/private/var/preferences/com.apple.wifi.known-networks.plist"

static HakiosKnownList *list;
static dispatch_queue_t writer;
static bool save_asked;                         /* (writer's) */

static void (*old_activate)(id, SEL);
static id (*old_object)(id, SEL, NSString *);
static void (*old_set)(id, SEL, id, NSString *);
static void (*old_add)(id, SEL, NSDictionary *);
static void (*old_remove_all)(id, SEL);
static NSDictionary *(*old_all)(id, SEL);
static BOOL (*old_allow)(id, SEL, NSInteger, NSError **);
static BOOL (*old_allow_known)(id, SEL, id, NSInteger, id, BOOL *, id, NSError **, NSUInteger *);

static void say(const char *format, ...) __printflike(1, 2);
static void
say(const char *format, ...)
{
	va_list list_of;

	va_start(list_of, format);
	printf("hakios: wifi: ");
	vprintf(format, list_of);
	printf("\n");
	fflush(stdout);
	va_end(list_of);
}

static bool
is_known(id store)
{
	return ((NSInteger (*)(id, SEL))objc_msgSend)(store, sel_registerName("type")) == STORE_KNOWN;
}

/* The list written two seconds from now: a join changes it a dozen times over. */
static void
save_soon(void)
{
	dispatch_async(writer, ^{
		if (save_asked) {
			return;
		}
		save_asked = true;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), writer, ^{
			save_asked = false;
			if ([list save]) {
				say("the list is kept: %lu known", (unsigned long)[list count]);
			} else {
				say("the list could NOT be kept: %s", strerror(errno));
			}
		});
	});
}

static void
new_activate(id self, SEL cmd)
{
	old_activate(self, cmd);
	if (is_known(self)) {
		int (*device)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "MKBDeviceUnlockedSinceBoot");
		int (*user)(int) = (int (*)(int))dlsym(RTLD_DEFAULT, "MKBUserUnlockedSinceBoot");
		NSDictionary *has = old_all(self, sel_registerName("dictionaryRepresentation"));
		struct stat st;
		const bool file = stat(SYSTEM_FILE, &st) == 0;

		say("known networks: %lu in the system's store (its file is %s), %lu in ours; unlocked since boot: %d, %d",
		    (unsigned long)has.count, file ? "there" : "NOT there", (unsigned long)[list count], device != NULL ? device() : -1,
		    user != NULL ? user(0) : -1);
		/* (what the system has and we have not: this library's first start, or a list written behind our back) */
		if ([list addEntries:has]) {
			save_soon();
		}
	}
}

static id
new_object(id self, SEL cmd, NSString *key)
{
	id object = old_object(self, cmd, key);

	return object == nil && is_known(self) ? [list objectForKey:key] : object;
}

static NSDictionary *
new_all(id self, SEL cmd)
{
	NSDictionary *has = old_all(self, cmd);

	return is_known(self) ? [list mergedWith:has] : has;
}

static void
new_set(id self, SEL cmd, id object, NSString *key)
{
	old_set(self, cmd, object, key);
	if (is_known(self) && [list setObject:object forKey:key]) {
		save_soon();
	}
}

static void
new_add(id self, SEL cmd, NSDictionary *entries)
{
	old_add(self, cmd, entries);
	if (is_known(self) && [list addEntries:entries]) {
		save_soon();
	}
}

static void
new_remove_all(id self, SEL cmd)
{
	old_remove_all(self, cmd);
	if (is_known(self) && [list removeAll]) {
		save_soon();
	}
}

/* An error's reason without the names there may be in it: its number, and its text when nothing is quoted there. */
static NSString *
reason_of(NSError *error)
{
	NSString *text = error.localizedDescription;

	if (error == nil) {
		return @"no reason given";
	}
	if (text == nil || [text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"'\"<=:"]].location != NSNotFound) {
		text = @"(not said here)";
	}
	return [NSString stringWithFormat:@"%@ %ld, %@", error.domain, (long)error.code, text];
}

static BOOL
new_allow(id self, SEL cmd, NSInteger trigger, NSError **error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	const BOOL yes = old_allow(self, cmd, trigger, to);

	say("auto-join, trigger %ld: %s%s", (long)trigger, yes ? "allowed" : "NOT allowed: ",
	    yes ? "" : reason_of(*to).UTF8String);
	return yes;
}

static BOOL
new_allow_known(id self, SEL cmd, id network, NSInteger trigger, id seamless, BOOL *defer, id queue, NSError **error, NSUInteger *reason)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	NSUInteger why = 0;
	const BOOL yes = old_allow_known(self, cmd, network, trigger, seamless, defer, queue, to,
	    reason != NULL ? reason : &why);

	say("auto-join, trigger %ld: a known network is %s%s (%lu)", (long)trigger, yes ? "allowed" : "NOT allowed: ",
	    yes ? "" : reason_of(*to).UTF8String, (unsigned long)(reason != NULL ? *reason : why));
	return yes;
}

struct method {
	const char *name, *types;               /* what it returns, then each argument: a letter each */
	IMP with;
	void *old;
};

/* Whether CLASS has M, with the arguments known here. */
static bool
is_as_known(Class class, const struct method *m)
{
	Method method = class_getInstanceMethod(class, sel_registerName(m->name));
	char has[64] = "", *type;
	unsigned n;

	if (method == NULL) {
		say("no -[%s %s]", class_getName(class), m->name);
		return false;
	}
	type = method_copyReturnType(method);
	has[0] = type[0];
	free(type);
	n = method_getNumberOfArguments(method);
	for (unsigned i = 2; i < n && i < sizeof(has); i++) {   /* (after self and _cmd) */
		type = method_copyArgumentType(method, i);
		has[i - 1] = type[0];
		free(type);
	}
	if (strcmp(has, m->types) != 0) {
		say("-[%s %s] is \"%s\", not \"%s\": left alone", class_getName(class), m->name, has, m->types);
		return false;
	}
	return true;
}

/* All COUNT methods of CLASS replaced, or none. */
static void
replace(Class class, const struct method *m, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		if (!is_as_known(class, &m[i])) {
			return;
		}
	}
	for (unsigned i = 0; i < count; i++) {
		Method method = class_getInstanceMethod(class, sel_registerName(m[i].name));

		*(IMP *)m[i].old = method_getImplementation(method);    /* (there before anybody can call the new one) */
		(void)method_setImplementation(method, m[i].with);
	}
}

__attribute__((constructor)) static void
start(void)
{
	static const struct method stores[] = {
		{ "dictionaryRepresentation", "@", (IMP)new_all, &old_all },
		{ "setObject:forKey:", "v@@", (IMP)new_set, &old_set },
		{ "addEntriesFromDictionary:", "v@", (IMP)new_add, &old_add },
		{ "removeAllEntries", "v", (IMP)new_remove_all, &old_remove_all },
		{ "objectForKey:", "@@", (IMP)new_object, &old_object },
		{ "activate", "v", (IMP)new_activate, &old_activate },
	}, joins[] = {
		{ "__allowAutoJoinWithTrigger:error:", "Bq^", (IMP)new_allow, &old_allow },
		{ "__calloutToAllowKnownNetwork:trigger:allowForSeamlessSSIDTransition:defer:queue:error:reason:", "B@q@^@^^",
		  (IMP)new_allow_known, &old_allow_known },
	};
	Class store = objc_getClass("CWFKeyValueStore"), joiner = objc_getClass("CWFAutoJoinManager");

	if (store == Nil || joiner == Nil) {
		say("CoreWiFi is not what it was: the list of known networks is the system's alone");
		return;
	}
	writer = dispatch_queue_create("hakios.wifi.known", DISPATCH_QUEUE_SERIAL);
	list = [[HakiosKnownList alloc] initWithFile:LIST_FILE];
	/* (all of the list's or none: a store read through us and written past us would bring back what was forgotten) */
	replace(store, stores, sizeof(stores) / sizeof(stores[0]));
	replace(joiner, &joins[0], 1);
	replace(joiner, &joins[1], 1);
}
