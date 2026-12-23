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
#import <time.h>

#import "known_list.h"

#define SAY_WHO         "wifi"
#import "../objc_replace.h"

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
static BOOL (*old_allow_candidate)(id, SEL, id, NSInteger, BOOL *, NSError **, NSUInteger *);
static NSArray *(*old_scan)(id, SEL, NSArray *, NSArray *, BOOL, NSUInteger, NSUInteger, BOOL, BOOL, BOOL, id, NSError **);
static BOOL (*old_match)(id, SEL, NSArray *, BOOL, id, NSError **);
static BOOL (*old_discover)(id, SEL, id, NSError **);
static BOOL (*old_associate)(id, SEL, id, NSError **);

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

/* The steps after a network is allowed: the scan, what of it is a network that is known, whether that one may be joined, and the join. */
static NSArray *
new_scan(id self, SEL cmd, NSArray *channels, NSArray *names, BOOL passive, NSUInteger dwell, NSUInteger age, BOOL cached, BOOL before, BOOL known,
    id context, NSError **error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	NSArray *found = old_scan(self, cmd, channels, names, passive, dwell, age, cached, before, known, context, to);

	say("auto-join: a scan of %lu channels for %lu names%s%s: %lu found%s%s", (unsigned long)channels.count, (unsigned long)names.count,
	    cached ? ", from what is kept" : "", before ? ", before a join" : "", (unsigned long)found.count, *to != nil ? "; " : "",
	    *to != nil ? reason_of(*to).UTF8String : "");
	return found;
}

/*
 * What the system asks the driver for on such a scan's behalf, and what it hands back before anything is left out of it. Numbers
 * alone: a network's name is nobody else's business.
 */
static NSArray *(*old_ask)(id, SEL, id, NSArray **, NSError **);
static long long
number_of(id object, const char *name)
{
	const SEL asked = sel_registerName(name);

	return [object respondsToSelector:asked] ? ((long long (*)(id, SEL))objc_msgSend)(object, asked) : -1;
}

static NSArray *
new_ask(id self, SEL cmd, id parameters, NSArray *__autoreleasing *channels, NSError *__autoreleasing *error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	NSArray *found = ((NSArray *(*)(id, SEL, id, NSArray *__autoreleasing *, NSError *__autoreleasing *))(void *)old_ask)(self, cmd, parameters,
	    channels, to);
	long long youngest = -1, oldest = -1;

	for (id one in found) {
		const long long age = number_of(one, "age");

		youngest = youngest < 0 || age < youngest ? age : youngest;
		oldest = MAX(oldest, age);
	}
	say("auto-join: asked for: age %lld of the kept ones %lld, type %lld, flags %llx, kind %lld, radio %lld, weakest %lld, %lld times, %lld ms each"
	    ": %lu came, ages %lld to %lld%s%s", number_of(parameters, "maximumAge"), number_of(parameters, "acceptableCacheAge"),
	    number_of(parameters, "scanType"), number_of(parameters, "scanFlags"), number_of(parameters, "BSSType"), number_of(parameters, "PHYMode"),
	    number_of(parameters, "minimumRSSI"), number_of(parameters, "numberOfScans"), number_of(parameters, "dwellTime"),
	    (unsigned long)found.count, youngest, oldest, *to != nil ? "; " : "", *to != nil ? reason_of(*to).UTF8String : "");
	return found;
}

static BOOL
new_match(id self, SEL cmd, NSArray *found, BOOL scan, id context, NSError **error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	const BOOL yes = old_match(self, cmd, found, scan, context, to);

	say("auto-join: %lu found, matched and joined: %s%s", (unsigned long)found.count, yes ? "yes" : "no: ", yes ? "" : reason_of(*to).UTF8String);
	return yes;
}

static BOOL
new_allow_candidate(id self, SEL cmd, id candidate, NSInteger trigger, BOOL *defer, NSError **error, NSUInteger *reason)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	NSUInteger why = 0;
	const BOOL yes = old_allow_candidate(self, cmd, candidate, trigger, defer, to, reason != NULL ? reason : &why);

	say("auto-join, trigger %ld: a candidate is %s%s (%lu%s)", (long)trigger, yes ? "allowed" : "NOT allowed: ",
	    yes ? "" : reason_of(*to).UTF8String, (unsigned long)(reason != NULL ? *reason : why), defer != NULL && *defer ? ", later" : "");
	return yes;
}

static BOOL
new_discover(id self, SEL cmd, id context, NSError **error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	const BOOL yes = old_discover(self, cmd, context, to);

	say("auto-join: looking for the known networks: %s%s", yes ? "one is joined" : "none joined: ", yes ? "" : reason_of(*to).UTF8String);
	return yes;
}

static BOOL
new_associate(id self, SEL cmd, id parameters, NSError **error)
{
	NSError *__autoreleasing own = nil, *__autoreleasing *to = error != NULL ? error : &own;
	const BOOL yes = old_associate(self, cmd, parameters, to);

	say("auto-join: the join: %s%s", yes ? "done" : "FAILED: ", yes ? "" : reason_of(*to).UTF8String);
	return yes;
}

/*
 * How old a network's word is, the system works out from a time stamp of the driver's that ours has no place for: a stamp of
 * nought was as old as the phone's start, so of everything a scan heard nothing was young enough and no known network was ever
 * joined unasked. What our driver hands over it heard in the scan just made: a moment ago.
 */
static unsigned long long (*old_stamp)(id, SEL);
static unsigned long long
new_stamp(id self, SEL cmd)
{
	const unsigned long long stamp = old_stamp(self, cmd);

	return stamp != 0 ? stamp : clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - 5 * NSEC_PER_MSEC;
}

__attribute__((constructor)) static void
start(void)
{
	static const struct method stamps[] = { { "timestamp", "Q", (IMP)new_stamp, &old_stamp } };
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
		{ "__calloutToAllowJoinCandidate:trigger:defer:error:reason:", "B@q^^^", (IMP)new_allow_candidate, &old_allow_candidate },
		{ "__performScanWithChannelList:SSIDList:passive:dwellTime:maxCacheAge:cacheOnly:isPreAssociationScan:checkForKnownNetworks:context:error:",
		  "@@@BQQBBB@^", (IMP)new_scan, &old_scan },
		{ "__calloutToScanForNetworksWithParameters:scanChannels:error:", "@@^^", (IMP)new_ask, &old_ask },
		{ "__matchAndJoinScanResults:allowPreAssociationScan:context:error:", "B@B@^", (IMP)new_match, &old_match },
		{ "__discoverKnownNetworksWithContext:error:", "B@^", (IMP)new_discover, &old_discover },
		{ "__calloutToAssociateWithParameters:error:", "B@^", (IMP)new_associate, &old_associate },
	};
	Class store = objc_getClass("CWFKeyValueStore"), joiner = objc_getClass("CWFAutoJoinManager");

	if (store == Nil || joiner == Nil) {
		say("CoreWiFi is not what it was: the list of known networks is the system's alone");
		return;
	}
	if (objc_getClass("CWFScanResult") != Nil) {
		replace(objc_getClass("CWFScanResult"), stamps, 1);
	}
	writer = dispatch_queue_create("hakios.wifi.known", DISPATCH_QUEUE_SERIAL);
	list = [[HakiosKnownList alloc] initWithFile:LIST_FILE];
	/* (all of the list's or none: a store read through us and written past us would bring back what was forgotten) */
	replace(store, stores, sizeof(stores) / sizeof(stores[0]));
	for (unsigned i = 0; i < sizeof(joins) / sizeof(joins[0]); i++) {
		replace(joiner, &joins[i], 1);
	}
}
