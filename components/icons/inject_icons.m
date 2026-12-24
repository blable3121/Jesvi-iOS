/*
 * The icons over a restart, and the names under them.
 *
 * IconServices keeps each picture it has drawn (systemgroup.com.apple.lsd.iconscache), with a token: the state of
 * LaunchServices' database then, and the identity of what the icon was made of. As the database here is another state at each
 * start, every icon was "stale", and iconservicesagent drew them all again: 39 s of processor time in the first two minutes of
 * each start, while the home screen waited for the same cores. An icon made of the same thing is the same icon: it is taken
 * for good (ICONS_STALE=1 in the environment, by the boot-arg exec_env: Apple's answer is left).
 *
 * And iconservicesagent begins by throwing the whole store away if there is an access control list on its folder. The one that
 * containermanagerd gives the group container is handed down to it here, at every start: it is taken off before that look.
 *
 * What became of the looks into the store is said once they come to rest; and in SpringBoard, when each name under an icon was
 * drawn and how long it took.
 */
#import <Foundation/Foundation.h>
#import <mach/mach_time.h>
#import <objc/message.h>
#import <stdatomic.h>
#import <sys/acl.h>
#include <pwd.h>
#include <unistd.h>

#define SAY_WHO         "icons"
#import "../objc_replace.h"

enum { TOKEN_VALID, TOKEN_STALE, TOKEN_INVALID, TOKENS };       /* what -[ISConcreteIcon assessValidationToken:] answers */
#define NAMES_SAID      40

static NSUInteger (*old_assess)(id, SEL, NSData *);
static id (*old_from_store)(id, SEL, id);
static id (*old_add_unit)(id, SEL, NSData *);
static id (*old_label)(id, SEL, id);

static _Atomic unsigned tokens[TOKENS], looks, nothing, kept, not_kept, news;
static _Atomic bool waiting;
static bool stale_too;
static uint64_t began;

static double
since(uint64_t from)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		(void)mach_timebase_info(&base);
	}
	return (double)(mach_absolute_time() - from) * base.numer / base.denom / 1e9;
}

/* Said three seconds after the last of them. */
static void
say_when_quiet(void)
{
	static void (^look)(void);
	static dispatch_once_t once;

	atomic_fetch_add(&news, 1);
	if (atomic_exchange(&waiting, true)) {
		return;
	}
	dispatch_once(&once, ^{
		__block unsigned seen = 0;
		dispatch_queue_t queue = dispatch_queue_create("hakios.icons.say", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_UTILITY, 0));

		look = ^{
			const unsigned now = atomic_load(&news);

			if (now != seen) {
				seen = now;
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * (int64_t)NSEC_PER_SEC), queue, look);
				return;
			}
			atomic_store(&waiting, false);
			say("%s after %.0f s: %u looked for in the store, %u not there; %u good, %u of another database but the same icon%s, "
			    "%u no longer good; %u stored, %u could NOT be", getprogname(), since(began), atomic_load(&looks),
			    atomic_load(&nothing), atomic_load(&tokens[TOKEN_VALID]), atomic_load(&tokens[TOKEN_STALE]),
			    stale_too ? " (taken for good)" : "", atomic_load(&tokens[TOKEN_INVALID]), atomic_load(&kept), atomic_load(&not_kept));
		};
	});
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), look);
}

static NSUInteger
new_assess(id self, SEL cmd, NSData *token)
{
	const NSUInteger is = old_assess(self, cmd, token);

	if (is < TOKENS) {
		atomic_fetch_add(&tokens[is], 1);
		say_when_quiet();
	}
	return is == TOKEN_STALE && stale_too ? TOKEN_VALID : is;
}

static id
new_from_store(id self, SEL cmd, id descriptor)
{
	id image = old_from_store(self, cmd, descriptor);

	atomic_fetch_add(&looks, 1);
	if (image == nil) {
		atomic_fetch_add(&nothing, 1);
	}
	say_when_quiet();
	return image;
}

static id
new_add_unit(id self, SEL cmd, NSData *data)
{
	id unit = old_add_unit(self, cmd, data);

	atomic_fetch_add(unit != nil ? &kept : &not_kept, 1);
	say_when_quiet();
	return unit;
}

static id
new_label(id self, SEL cmd, id parameters)
{
	static _Atomic unsigned count;
	const uint64_t from = mach_absolute_time();
	id image = old_label(self, cmd, parameters);
	const unsigned n = atomic_fetch_add(&count, 1);

	if (n < NAMES_SAID) {
		say("name %u at %.2f s, %.1f ms%s", n + 1, since(began), since(from) * 1000, image != nil ? "" : ": NO picture");
	}
	return image;
}

/* The store's folders without the access control list handed down to them; before the program itself begins. */
static void
store_keep(void)
{
	NSString *caches = @"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache";
	NSArray<NSString *> *stores = [NSFileManager.defaultManager contentsOfDirectoryAtPath:caches error:NULL];

	for (NSString *name in [stores ?: @[] arrayByAddingObject:@""]) {      /* (the caches' own last: what is made in it later) */
		NSString *path = [caches stringByAppendingPathComponent:name];
		acl_t list = acl_get_file(path.fileSystemRepresentation, ACL_TYPE_EXTENDED), none;

		if (list == NULL) {
			continue;
		}
		none = acl_init(0);
		if (acl_set_file(path.fileSystemRepresentation, ACL_TYPE_EXTENDED, none) != 0) {
			say("the access control list of \"%s\" stays (%s): the store will be thrown away", name.UTF8String, strerror(errno));
		}
		acl_free(none);
		acl_free(list);
		say("the access control list of \"%s\" taken off", name.UTF8String);
	}
	/*
	 * The program also wants the store's owner by name (fileOwnerAccountName, "_iconservices": its own account). It starts
	 * before the directory service answers, the name was then nil, and the store went. Its own name is waited for.
	 */
	struct passwd *own = getpwuid(geteuid());
	unsigned waited = 0;

	for (; own == NULL && waited < 10000; waited += 50) {
		usleep(50 * 1000);
		own = getpwuid(geteuid());
	}
	for (NSString *name in stores) {
		NSString *path = [caches stringByAppendingPathComponent:name];

		say("the account %u is %s after %u ms; the store's owner: %s, its list: %s, made for build %s", geteuid(), own != NULL ? own->pw_name : "(no name)", waited,
		    [[NSFileManager.defaultManager attributesOfItemAtPath:path error:NULL].fileOwnerAccountName ?: @"(no name)" UTF8String], acl_get_file(path.fileSystemRepresentation, ACL_TYPE_EXTENDED) != NULL ? "there" : "none",
		    [[[NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"__cache_info__"]] description] ?: @"(none)" UTF8String]);
		say("%s: %lu files as the last start left them", name.UTF8String, (unsigned long)[NSFileManager.defaultManager
		    contentsOfDirectoryAtPath:[caches stringByAppendingPathComponent:name] error:NULL].count);
	}
}

/*
 * The store emptied by order. LaunchServices says "CoreTypes" has changed (clearCachedItemsForBundeID:, its name there) each
 * time its daemon has gone over the system's programs, which an iPhone's does after an update and this one's at every
 * start: every icon went, and was drawn again. In the first minutes after the start such an order is answered as done and
 * not carried out: a store of another system went before it (the build it was made for is looked at first). Later ones are.
 */
#define ORDERS_IGNORED_S        300
static void (*old_clear_of)(id, SEL, NSString *, void (^)(BOOL, NSError *));
static void (*old_clear)(id, SEL, void (^)(BOOL, NSError *));

static bool
clear_ignored(NSString *what)
{
	const uint64_t up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_SEC;
	const bool ignored = up < ORDERS_IGNORED_S;

	say("told by %d, %llu s after the start, to empty the store (%s): %s", [NSXPCConnection currentConnection].processIdentifier, up, what.UTF8String,
	    ignored ? "kept" : "done");
	return ignored;
}

static void
new_clear_of(id self, SEL _cmd, NSString *bundle, void (^reply)(BOOL, NSError *))
{
	if ([bundle rangeOfString:@"coretypes" options:NSCaseInsensitiveSearch].length == 0 || !clear_ignored(bundle)) {
		old_clear_of(self, _cmd, bundle, reply);
	} else if (reply != nil) {
		reply(YES, nil);
	}
}

static void
new_clear(id self, SEL _cmd, void (^reply)(BOOL, NSError *))
{
	if (!clear_ignored(@"all of it")) {
		old_clear(self, _cmd, reply);
	} else if (reply != nil) {
		reply(YES, nil);
	}
}

/* How many pictures the store has at the start: none, and they did not last. */
static void
store_seen(void)
{
	id manager = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("ISIconManager"), sel_registerName("sharedInstance"));
	id cache = ((id (*)(id, SEL))objc_msgSend)(manager, sel_registerName("iconCache"));
	NSURL *url = ((id (*)(id, SEL))objc_msgSend)(cache, sel_registerName("cacheURL"));
	NSArray<NSURL *> *files = [NSFileManager.defaultManager contentsOfDirectoryAtURL:url includingPropertiesForKeys:nil options:0 error:NULL];
	NSNumber *size = nil;

	(void)[[url URLByAppendingPathComponent:@"store.index"] getResourceValue:&size forKey:NSURLFileSizeKey error:NULL];
	say("%s: %lu files in the store, its index %lld bytes", getprogname(), (unsigned long)files.count, size.longLongValue);
}

__attribute__((constructor)) static void
start(void)
{
	static const struct method icon[] = {
		{ "assessValidationToken:", "Q@", (IMP)new_assess, &old_assess },
		{ "_imageFromStoreForDescriptor:", "@@", (IMP)new_from_store, &old_from_store },
	}, store[] = {
		{ "addUnitWithData:", "@@", (IMP)new_add_unit, &old_add_unit },
	}, names[] = {
		{ "labelImageWithParameters:", "@@", (IMP)new_label, &old_label },
	};
	Class class;

	began = mach_absolute_time();
	stale_too = getenv("ICONS_STALE") == NULL;
	if ((class = objc_getClass("ISConcreteIcon")) != Nil) {
		(void)replace(class, icon, 2);
	}
	if ((class = objc_getClass("ISStore")) != Nil) {
		(void)replace(class, store, 1);
	}
	if ((class = objc_getClass("SBIconLabelImageCache")) != Nil) {
		(void)replace(class, names, 1);
	}
	if (strcmp(getprogname(), "iconservicesagent") == 0) {
		static const struct method orders[] = {
			{ "clearCachedItemsForBundeID:reply:", "v@@", (IMP)new_clear_of, &old_clear_of },
			{ "clearAllCachedItemsWithReply:", "v@", (IMP)new_clear, &old_clear },
		};

		if ((class = objc_getClass("IconCacheService")) != Nil) {
			(void)replace(class, orders, 2);
		}
		store_keep();
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			store_seen();
		});
	}
}
