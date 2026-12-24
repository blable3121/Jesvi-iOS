/*
 * libhakios-sources.dylib: the App Store application shows the applications of lists that the owner of the phone adds.
 *
 * Apple's own pages want an account's session that is signed by Apple's FairPlay, which is not there on such a phone: they
 * stay empty. Over them comes one page: what the added sources offer (lists in the form AltStore and SideStore read), a
 * search, a page for each application, GET, OPEN; and an IPA that is on the phone already (Files, Safari's downloads) is
 * installed from there. The sources it begins with (FIRST_SOURCES) are the makers' own lists and one of open-source
 * applications picked by hand (picks.json, made by tools/app-picks.py); the owner takes away and adds. Apple's catalog is not shown: what is in it cannot be had without Apple's own signature and keys.
 *
 * GET loads the IPA and has it installed by hakios-appd (components/installer/appd.m): "INSTALL PATH\n" over APPD_SOCKET,
 * answered by the lines "installing N %", "done: NAME", "failed: WHY". Said on /dev/console: "hakios-sources: ...".
 *
 * That the App Store's application can carry pages of one's own, and that it wants them only once it is active, was found
 * by ios-hyper (components/store/storepages.m there); this is written anew, for sources alone.
 */
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../installer/appd.h"

#define SOURCES         @"HakiosSources"
#define FIRST_SOURCES   @[ \
	@"https://raw.githubusercontent.com/blable3121/Jesvi-iOS/ios27-c2s/components/store/picks.json", \
	@"https://apps.altstore.io/", \
	@"https://community-apps.sidestore.io/sidecommunity.json", \
	@"https://alt.getutm.app", \
	@"https://altstore.oatmealdome.me", \
	@"https://provenance-emu.com/apps.json", \
	@"https://alt.crystall1ne.dev", \
	@"https://pokemmo.com/altstore/", \
]
#define LIST_MOST       (32 << 20)      /* bytes of a list: more is no list */
#define CHANGED         @"HakiosSourcesChanged"

static void
say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);

static void
say(NSString *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	NSString *words = [[NSString alloc] initWithFormat:format arguments:arguments];
	va_end(arguments);
	const char *line = [NSString stringWithFormat:@"hakios-sources: %@\n", words].UTF8String;
	const int console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (console >= 0) {
		(void)write(console, line, strlen(line));
		close(console);
	}
}

/* ---- what a list says */

@interface HKApp : NSObject
@property (copy) NSString *name, *identifier, *developer, *subtitle, *about, *version, *source;
@property (strong) NSURL *icon, *download;
@property (copy) NSArray<NSURL *> *pictures;
@property long long size;
@end
@implementation HKApp
@end

static NSString *
text(id value)
{
	return [value isKindOfClass:NSString.class] ? value : @"";
}

/* (a list is somebody's text: an address of the web and nothing else is taken from it) */
static NSURL *
address(id value)
{
	NSURL *url = text(value).length > 0 ? [NSURL URLWithString:text(value)] : nil;

	return [@[ @"https", @"http" ] containsObject:url.scheme.lowercaseString ?: @""] && url.host.length > 0 ? url : nil;
}

static NSArray<HKApp *> *
read_list(NSData *data, NSString *source, NSString **name)
{
	id root = data != nil && data.length <= LIST_MOST ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
	NSMutableArray<HKApp *> *apps = [NSMutableArray array];

	if (![root isKindOfClass:NSDictionary.class] || ![root[@"apps"] isKindOfClass:NSArray.class]) {
		return nil;
	}
	*name = text(root[@"name"]).length > 0 ? root[@"name"] : [NSURL URLWithString:source].host;
	for (NSDictionary *each in root[@"apps"]) {
		if (![each isKindOfClass:NSDictionary.class]) {
			continue;
		}
		HKApp *app = [HKApp new];
		NSArray *versions = [each[@"versions"] isKindOfClass:NSArray.class] ? each[@"versions"] : @[];
		NSDictionary *newest = [versions.firstObject isKindOfClass:NSDictionary.class] ? versions.firstObject : each;
		id pictures = each[@"screenshots"] ?: each[@"screenshotURLs"];
		NSMutableArray<NSURL *> *urls = [NSMutableArray array];

		app.name = text(each[@"name"]);
		app.identifier = text(each[@"bundleIdentifier"]);
		app.developer = text(each[@"developerName"]);
		app.subtitle = text(each[@"subtitle"]);
		app.about = text(each[@"localizedDescription"]);
		app.icon = address(each[@"iconURL"]);
		app.version = text(newest[@"version"]);
		app.download = address(newest[@"downloadURL"]);
		app.size = [newest[@"size"] isKindOfClass:NSNumber.class] ? [newest[@"size"] longLongValue] : 0;
		app.source = source;
		if ([pictures isKindOfClass:NSDictionary.class]) {
			pictures = pictures[@"iphone"];
		}
		for (id picture in [pictures isKindOfClass:NSArray.class] ? pictures : @[]) {
			NSURL *url = address([picture isKindOfClass:NSDictionary.class] ? picture[@"imageURL"] : picture);

			if (url != nil && urls.count < 10) {
				[urls addObject:url];
			}
		}
		app.pictures = urls;
		if (app.name.length > 0 && app.identifier.length > 0 && app.download != nil) {
			[apps addObject:app];
		}
	}
	return apps;
}

/* ---- the lists, and what is being got */

@interface HKStore : NSObject <NSURLSessionDownloadDelegate>
@property (copy, nonatomic) NSArray<NSString *> *sources;
@property (strong) NSMutableDictionary<NSString *, NSArray<HKApp *> *> *apps;      /* by source */
@property (strong) NSMutableDictionary<NSString *, NSString *> *names;             /* by source: its own, or what is wrong */
@property (strong) NSMutableDictionary<NSString *, NSString *> *states;            /* by application: what its button says */
@property (strong) NSURLSession *downloads;
@property (copy) NSString *file;                /* the IPA of the owner's own that is being installed */
@end

@implementation HKStore

+ (HKStore *)shared
{
	static HKStore *shared;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		shared = [HKStore new];
		shared.apps = [NSMutableDictionary dictionary];
		shared.names = [NSMutableDictionary dictionary];
		shared.states = [NSMutableDictionary dictionary];
		shared.downloads = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration
		    delegate:shared delegateQueue:NSOperationQueue.mainQueue];
	});
	return shared;
}

- (NSArray<NSString *> *)sources
{
	return [NSUserDefaults.standardUserDefaults stringArrayForKey:SOURCES] ?: FIRST_SOURCES;
}

- (void)setSources:(NSArray<NSString *> *)sources
{
	[NSUserDefaults.standardUserDefaults setObject:sources forKey:SOURCES];
	[self load];
}

- (void)changed
{
	[NSNotificationCenter.defaultCenter postNotificationName:CHANGED object:nil];
}

- (void)load
{
	for (NSString *source in self.sources) {
		NSURL *url = address(source);

		if (url == nil) {
			continue;
		}
		[[NSURLSession.sharedSession dataTaskWithURL:url completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
			NSString *name = nil;
			NSArray<HKApp *> *apps = read_list(data, source, &name);

			(void)response;
			dispatch_async(dispatch_get_main_queue(), ^{
				if (apps != nil) {
					self.apps[source] = apps;
				}
				self.names[source] = name ?: [NSString stringWithFormat:@"%@: %@", url.host,
				    error != nil ? error.localizedDescription : @"no list of applications there"];
				say(@"a source: %lu applications", (unsigned long)apps.count);
				[self changed];
			});
		}] resume];
	}
	[self changed];
}

- (void)state:(NSString *)state of:(NSString *)identifier
{
	self.states[identifier] = state;
	[self changed];
}

- (void)get:(HKApp *)app
{
	if (self.states[app.identifier] != nil) {
		return;
	}
	[self state:@"0 %" of:app.identifier];
	NSURLSessionDownloadTask *task = [self.downloads downloadTaskWithURL:app.download];
	task.taskDescription = app.identifier;
	[task resume];
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didWriteData:(int64_t)more
    totalBytesWritten:(int64_t)got totalBytesExpectedToWrite:(int64_t)all
{
	NSString *state = all > 0 ? [NSString stringWithFormat:@"%lld %%", got * 100 / all] : @"…";

	(void)session;
	(void)more;
	if (![state isEqualToString:self.states[task.taskDescription] ?: @""]) {
		[self state:state of:task.taskDescription];
	}
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didFinishDownloadingToURL:(NSURL *)file
{
	NSString *identifier = task.taskDescription;
	NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".ipa"]];
	const NSInteger status = [task.response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)task.response).statusCode : 200;

	(void)session;
	if (status != 200 || ![NSFileManager.defaultManager moveItemAtPath:file.path toPath:path error:nil]) {
		[self ended:identifier why:status != 200 ? [NSString stringWithFormat:@"The server says %ld", (long)status] : @"No room"];
		return;
	}
	[self state:@"Installing" of:identifier];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = [self install:path];

		[NSFileManager.defaultManager removeItemAtPath:path error:nil];
		dispatch_async(dispatch_get_main_queue(), ^{
			[self ended:identifier why:why];
		});
	});
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error
{
	(void)session;
	if (error != nil) {
		[self ended:task.taskDescription why:error.localizedDescription];
	}
}

/* An IPA of the owner's own; the file is a copy that is ours. */
- (void)installFile:(NSURL *)file
{
	NSString *name = file.lastPathComponent;
	NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".ipa"]];

	if (![NSFileManager.defaultManager moveItemAtPath:file.path toPath:path error:nil]) {
		[self ended:name why:@"The file cannot be read"];
		return;
	}
	self.file = name;
	[self changed];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = [self install:path];

		[NSFileManager.defaultManager removeItemAtPath:path error:nil];
		dispatch_async(dispatch_get_main_queue(), ^{
			self.file = nil;
			[self ended:name why:why];
		});
	});
}

/* nil: it is installed */
- (NSString *)install:(NSString *)path
{
	struct sockaddr_un where = { .sun_family = AF_UNIX, .sun_path = APPD_SOCKET };
	const int appd = socket(AF_UNIX, SOCK_STREAM, 0);
	const char *request = [NSString stringWithFormat:@APPD_INSTALL "%@\n", path].UTF8String;
	NSString *why = @"The installer went away";
	char line[256];
	FILE *answers;

	if (appd < 0 || connect(appd, (struct sockaddr *)&where, sizeof(where)) != 0 ||
	    write(appd, request, strlen(request)) != (ssize_t)strlen(request) || (answers = fdopen(appd, "r")) == NULL) {
		why = [NSString stringWithFormat:@"The installer does not answer (%s)", strerror(errno)];
		if (appd >= 0) {
			close(appd);
		}
		return why;
	}
	while (fgets(line, sizeof(line), answers) != NULL) {
		line[strcspn(line, "\n")] = 0;
		if (strncmp(line, "done", 4) == 0) {
			why = nil;
		} else if (strncmp(line, "failed: ", 8) == 0) {
			why = @(line + 8) ?: why;
		}
	}
	fclose(answers);
	return why;
}

- (void)ended:(NSString *)identifier why:(NSString *)why
{
	say(@"%@", why != nil ? @"an application was NOT installed" : @"an application was installed");
	[self.states removeObjectForKey:identifier];
	[self changed];
	if (why != nil) {
		UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Not Installed" message:why
		    preferredStyle:UIAlertControllerStyleAlert];
		UIViewController *top = nil;

		[alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
			top = top ?: [scene isKindOfClass:UIWindowScene.class] ? ((UIWindowScene *)scene).keyWindow.rootViewController : nil;
		}
		while (top.presentedViewController != nil) {
			top = top.presentedViewController;
		}
		[top presentViewController:alert animated:YES completion:nil];
	}
}
@end

/* ---- pictures: asked for once, kept while there is room */

static void
picture(NSURL *url, void (^then)(UIImage *))
{
	static NSCache<NSURL *, UIImage *> *kept;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		kept = [NSCache new];
		kept.countLimit = 200;
	});
	UIImage *image = url != nil ? [kept objectForKey:url] : nil;
	if (image != nil || url == nil) {
		then(image);
		return;
	}
	[[NSURLSession.sharedSession dataTaskWithURL:url completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
		/* (made ready to draw here, not in the middle of a scroll) */
		UIImage *got = data != nil ? [[UIImage imageWithData:data] imageByPreparingForDisplay] : nil;

		(void)response;
		(void)error;
		if (got != nil) {
			[kept setObject:got forKey:url];
			dispatch_async(dispatch_get_main_queue(), ^{
				then(got);
			});
		}
	}] resume];
}

static UIImageView *
icon_view(CGFloat side)
{
	UIImageView *view = [UIImageView new];

	view.backgroundColor = UIColor.secondarySystemFillColor;
	view.layer.cornerRadius = side * 0.225;
	view.layer.cornerCurve = kCACornerCurveContinuous;
	view.clipsToBounds = YES;
	view.translatesAutoresizingMaskIntoConstraints = NO;
	[view.widthAnchor constraintEqualToConstant:side].active = YES;
	[view.heightAnchor constraintEqualToConstant:side].active = YES;
	return view;
}

static UILabel *
label(UIFontTextStyle style, UIColor *color, NSInteger lines)
{
	UILabel *made = [UILabel new];

	made.font = [UIFont preferredFontForTextStyle:style];
	made.textColor = color;
	made.numberOfLines = lines;
	return made;
}

/* ---- GET, how far it is, OPEN */

@interface HKButton : UIButton
@property (strong, nonatomic) HKApp *app;
@end
@implementation HKButton

+ (HKButton *)make
{
	UIButtonConfiguration *look = UIButtonConfiguration.grayButtonConfiguration;

	look.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
	look.contentInsets = NSDirectionalEdgeInsetsMake(5, 14, 5, 14);
	HKButton *button = [HKButton buttonWithConfiguration:look primaryAction:nil];
	[button addTarget:button action:@selector(tapped) forControlEvents:UIControlEventTouchUpInside];
	[button setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	[button setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	[NSNotificationCenter.defaultCenter addObserver:button selector:@selector(update) name:CHANGED object:nil];
	return button;
}

- (BOOL)installed
{
	Class proxy = objc_getClass("LSApplicationProxy");
	id one = self.app != nil && [proxy respondsToSelector:@selector(applicationProxyForIdentifier:)] ?
	    ((id (*)(Class, SEL, id))objc_msgSend)(proxy, @selector(applicationProxyForIdentifier:), self.app.identifier) : nil;

	return [one respondsToSelector:@selector(isInstalled)] && ((BOOL (*)(id, SEL))objc_msgSend)(one, @selector(isInstalled));
}

- (void)setApp:(HKApp *)app
{
	_app = app;
	[self update];
}

- (void)update
{
	NSString *state = self.app != nil ? HKStore.shared.states[self.app.identifier] : nil;
	UIButtonConfiguration *look = self.configuration;

	look.attributedTitle = [[NSAttributedString alloc] initWithString:state ?: self.installed ? @"OPEN" : @"GET"
	    attributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:15 weight:UIFontWeightBold] }];
	self.configuration = look;
	self.enabled = state == nil;
}

- (void)tapped
{
	if (self.installed) {
		id workspace = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("LSApplicationWorkspace"), @selector(defaultWorkspace));

		((BOOL (*)(id, SEL, id))objc_msgSend)(workspace, @selector(openApplicationWithBundleID:), self.app.identifier);
	} else {
		[HKStore.shared get:self.app];
	}
}
@end

/* ---- a row */

@interface HKCell : UITableViewCell
@property (strong, nonatomic) HKApp *app;
@end
@implementation HKCell {
	UIImageView *_icon;
	UILabel *_name, *_words;
	HKButton *_button;
}

- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)identifier
{
	if ((self = [super initWithStyle:style reuseIdentifier:identifier]) != nil) {
		_icon = icon_view(60);
		_name = label(UIFontTextStyleBody, UIColor.labelColor, 2);
		_words = label(UIFontTextStyleFootnote, UIColor.secondaryLabelColor, 2);
		_button = [HKButton make];
		UIStackView *words = [[UIStackView alloc] initWithArrangedSubviews:@[ _name, _words ]];
		words.axis = UILayoutConstraintAxisVertical;
		words.spacing = 2;
		UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[ _icon, words, _button ]];
		row.alignment = UIStackViewAlignmentCenter;
		row.spacing = 12;
		row.translatesAutoresizingMaskIntoConstraints = NO;
		[self.contentView addSubview:row];
		UILayoutGuide *in = self.contentView.layoutMarginsGuide;
		[NSLayoutConstraint activateConstraints:@[
			[row.leadingAnchor constraintEqualToAnchor:in.leadingAnchor], [row.trailingAnchor constraintEqualToAnchor:in.trailingAnchor],
			[row.topAnchor constraintEqualToAnchor:in.topAnchor], [row.bottomAnchor constraintEqualToAnchor:in.bottomAnchor],
		]];
	}
	return self;
}

- (void)setApp:(HKApp *)app
{
	_app = app;
	_name.text = app.name;
	_words.text = app.subtitle.length > 0 ? app.subtitle : app.developer;
	_button.app = app;
	_icon.image = nil;
	__weak HKCell *cell = self;
	picture(app.icon, ^(UIImage *image) {
		HKCell *now = cell;

		if (now != nil && now->_app == app) {       /* (the row may show another one since) */
			now->_icon.image = image;
		}
	});
}
@end

/* ---- an application's page */

@interface HKAppPage : UIViewController
@property (strong) HKApp *app;
@end
@implementation HKAppPage

- (void)viewDidLoad
{
	HKApp *app = self.app;
	UIScrollView *scroll = [[UIScrollView alloc] initWithFrame:self.view.bounds], *strip = [UIScrollView new];
	UIImageView *icon = icon_view(110);
	UILabel *name = label(UIFontTextStyleTitle2, UIColor.labelColor, 3);
	UILabel *by = label(UIFontTextStyleSubheadline, UIColor.secondaryLabelColor, 2);
	UILabel *facts = label(UIFontTextStyleFootnote, UIColor.secondaryLabelColor, 0);
	UILabel *about = label(UIFontTextStyleBody, UIColor.labelColor, 0);
	HKButton *button = [HKButton make];
	UIStackView *pictures = [UIStackView new];

	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	scroll.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	scroll.alwaysBounceVertical = YES;
	[self.view addSubview:scroll];
	name.text = app.name;
	by.text = app.developer;
	about.text = app.about.length > 0 ? app.about : app.subtitle;
	facts.text = [NSString stringWithFormat:@"Version %@%@\n%@\nFrom %@", app.version, app.size > 0 ? [@"  ·  " stringByAppendingString:
	    [NSByteCountFormatter stringFromByteCount:app.size countStyle:NSByteCountFormatterCountStyleFile]] : @"", app.identifier,
	    HKStore.shared.names[app.source] ?: app.source];
	button.app = app;
	picture(app.icon, ^(UIImage *image) {
		icon.image = image;
	});
	pictures.spacing = 10;
	pictures.translatesAutoresizingMaskIntoConstraints = NO;
	for (NSURL *url in app.pictures) {
		UIImageView *view = [UIImageView new];

		view.layer.cornerRadius = 18;
		view.clipsToBounds = YES;
		view.contentMode = UIViewContentModeScaleAspectFit;
		view.hidden = YES;
		[pictures addArrangedSubview:view];
		picture(url, ^(UIImage *image) {
			if (image.size.height > 0) {
				[view.widthAnchor constraintEqualToAnchor:view.heightAnchor
				    multiplier:image.size.width / image.size.height].active = YES;
				view.image = image;
				view.hidden = NO;
			}
		});
	}
	[strip addSubview:pictures];
	strip.showsHorizontalScrollIndicator = NO;
	strip.hidden = app.pictures.count == 0;
	UIStackView *words = [[UIStackView alloc] initWithArrangedSubviews:@[ name, by, button ]];
	words.axis = UILayoutConstraintAxisVertical;
	words.alignment = UIStackViewAlignmentLeading;
	words.spacing = 6;
	UIStackView *head = [[UIStackView alloc] initWithArrangedSubviews:@[ icon, words ]];
	head.alignment = UIStackViewAlignmentTop;
	head.spacing = 16;
	UIStackView *page = [[UIStackView alloc] initWithArrangedSubviews:@[ head, strip, about, facts ]];
	page.axis = UILayoutConstraintAxisVertical;
	page.spacing = 20;
	page.translatesAutoresizingMaskIntoConstraints = NO;
	[scroll addSubview:page];
	UILayoutGuide *in = scroll.contentLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[page.topAnchor constraintEqualToAnchor:in.topAnchor constant:12],
		[page.bottomAnchor constraintEqualToAnchor:in.bottomAnchor constant:-30],
		[page.leadingAnchor constraintEqualToAnchor:in.leadingAnchor constant:20],
		[page.trailingAnchor constraintEqualToAnchor:in.trailingAnchor constant:-20],
		[page.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor constant:-40],
		[strip.heightAnchor constraintEqualToConstant:400],
		[pictures.topAnchor constraintEqualToAnchor:strip.contentLayoutGuide.topAnchor],
		[pictures.bottomAnchor constraintEqualToAnchor:strip.contentLayoutGuide.bottomAnchor],
		[pictures.leadingAnchor constraintEqualToAnchor:strip.contentLayoutGuide.leadingAnchor],
		[pictures.trailingAnchor constraintEqualToAnchor:strip.contentLayoutGuide.trailingAnchor],
		[pictures.heightAnchor constraintEqualToAnchor:strip.frameLayoutGuide.heightAnchor],
	]];
}
@end

/* ---- the sources: add one, swipe one away */

@interface HKSourcesPage : UITableViewController
@end
@implementation HKSourcesPage

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Sources";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:self
	    action:@selector(add)];
	[NSNotificationCenter.defaultCenter addObserver:self.tableView selector:@selector(reloadData) name:CHANGED object:nil];
}

- (void)add
{
	UIAlertController *ask = [UIAlertController alertControllerWithTitle:@"Add Source"
	    message:@"The address of a list for AltStore or SideStore. Add only lists that you trust: its apps come from there, not from Apple."
	    preferredStyle:UIAlertControllerStyleAlert];

	[ask addTextFieldWithConfigurationHandler:^(UITextField *field) {
		field.placeholder = @"https://";
		field.keyboardType = UIKeyboardTypeURL;
		field.autocapitalizationType = UITextAutocapitalizationTypeNone;
		field.autocorrectionType = UITextAutocorrectionTypeNo;
	}];
	[ask addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[ask addAction:[UIAlertAction actionWithTitle:@"Add" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
		NSString *typed = [ask.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
		NSArray<NSString *> *now = HKStore.shared.sources;

		(void)action;
		if (typed.length > 0 && ![typed containsString:@"://"]) {
			typed = [@"https://" stringByAppendingString:typed];
		}
		if (address(typed) != nil && ![now containsObject:typed]) {
			HKStore.shared.sources = [now arrayByAddingObject:typed];
		}
	}]];
	[self presentViewController:ask animated:YES completion:nil];
}

- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section
{
	(void)table;
	(void)section;
	return (NSInteger)HKStore.shared.sources.count;
}

- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)path
{
	UITableViewCell *cell = [table dequeueReusableCellWithIdentifier:@"source"] ?:
	    [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"source"];
	NSString *source = HKStore.shared.sources[(NSUInteger)path.row];

	cell.textLabel.text = HKStore.shared.names[source] ?: @"…";
	cell.detailTextLabel.text = source;
	cell.detailTextLabel.textColor = UIColor.secondaryLabelColor;
	cell.selectionStyle = UITableViewCellSelectionStyleNone;
	return cell;
}

- (void)tableView:(UITableView *)table commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)path
{
	NSMutableArray<NSString *> *left = HKStore.shared.sources.mutableCopy;

	(void)table;
	if (style == UITableViewCellEditingStyleDelete) {
		[left removeObjectAtIndex:(NSUInteger)path.row];
		HKStore.shared.sources = left;
	}
}
@end

/* ---- the first page */

@interface HKListPage : UITableViewController <UISearchResultsUpdating, UIDocumentPickerDelegate>
@end
@implementation HKListPage {
	NSArray<NSString *> *_sources;          /* those that have something to show */
	NSArray<NSArray<HKApp *> *> *_shown;
}

- (void)viewDidLoad
{
	UISearchController *search = [[UISearchController alloc] initWithSearchResultsController:nil];

	[super viewDidLoad];
	self.title = @"Apps";
	search.searchResultsUpdater = self;
	search.obscuresBackgroundDuringPresentation = NO;
	search.searchBar.placeholder = @"Apps from your sources";
	self.navigationItem.searchController = search;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Sources" style:UIBarButtonItemStylePlain target:self
	    action:@selector(sources)];
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Install IPA" style:UIBarButtonItemStylePlain target:self
	    action:@selector(pick)];
	self.tableView.rowHeight = UITableViewAutomaticDimension;
	self.tableView.estimatedRowHeight = 82;
	[self.tableView registerClass:HKCell.class forCellReuseIdentifier:@"app"];
	self.refreshControl = [UIRefreshControl new];
	[self.refreshControl addTarget:HKStore.shared action:@selector(load) forControlEvents:UIControlEventValueChanged];
	[NSNotificationCenter.defaultCenter addObserver:self selector:@selector(update) name:CHANGED object:nil];
	[HKStore.shared load];
}

- (void)sources
{
	[self.navigationController pushViewController:[[HKSourcesPage alloc] initWithStyle:UITableViewStyleInsetGrouped] animated:YES];
}

- (void)pick
{
	UTType *ipa = [UTType typeWithFilenameExtension:@"ipa"] ?: UTTypeData;
	UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ ipa ] asCopy:YES];

	picker.delegate = self;
	[self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)files
{
	(void)picker;
	if (files.firstObject != nil && HKStore.shared.file == nil) {
		[HKStore.shared installFile:files.firstObject];
	}
}

- (void)updateSearchResultsForSearchController:(UISearchController *)search
{
	(void)search;
	[self update];
}

- (void)update
{
	NSString *words = self.navigationItem.searchController.searchBar.text ?: @"";
	NSMutableArray *sources = [NSMutableArray array], *shown = [NSMutableArray array];
	NSMutableSet<NSString *> *seen = [NSMutableSet set];
	NSUInteger all = 0;

	for (NSString *source in HKStore.shared.sources) {
		NSArray<HKApp *> *apps = HKStore.shared.apps[source] ?: @[];

		/* (each once: the first source that has it) */
		apps = [apps filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(HKApp *app, NSDictionary *bindings) {
			const BOOL new = ![seen containsObject:app.identifier];

			(void)bindings;
			[seen addObject:app.identifier];
			return new;
		}]];
		all += apps.count;
		if (words.length > 0) {
			apps = [apps filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(HKApp *app, NSDictionary *bindings) {
				(void)bindings;
				return [app.name localizedStandardContainsString:words] || [app.developer localizedStandardContainsString:words];
			}]];
		}
		if (apps.count > 0) {
			[sources addObject:source];
			[shown addObject:apps];
		}
	}
	[self.refreshControl endRefreshing];
	self.navigationItem.leftBarButtonItem.title = HKStore.shared.file != nil ? @"Installing…" : @"Install IPA";
	self.navigationItem.leftBarButtonItem.enabled = HKStore.shared.file == nil;
	if (![sources isEqual:_sources] || ![shown isEqual:_shown]) {  /* (not for each per cent of a download) */
		_sources = sources;
		_shown = shown;
		[self.tableView reloadData];
	}
	self.tableView.backgroundView = HKStore.shared.sources.count == 0 ? self.nothing : shown.count > 0 ? nil : self.none_found;
}

- (UIView *)nothing
{
	UILabel *title = label(UIFontTextStyleTitle2, UIColor.labelColor, 1);
	UILabel *words = label(UIFontTextStyleBody, UIColor.secondaryLabelColor, 0);
	UIButtonConfiguration *look = UIButtonConfiguration.filledButtonConfiguration;
	UIView *around = [UIView new];

	title.text = @"No Sources";
	words.text = @"Apple's own store needs a real iPhone. Add a source for AltStore or SideStore to get apps here.";
	words.textAlignment = NSTextAlignmentCenter;
	look.title = @"Add Source";
	look.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
	UIButton *button = [UIButton buttonWithConfiguration:look primaryAction:nil];
	[button addTarget:self action:@selector(first) forControlEvents:UIControlEventTouchUpInside];
	UIStackView *all = [[UIStackView alloc] initWithArrangedSubviews:@[ title, words, button ]];
	all.axis = UILayoutConstraintAxisVertical;
	all.alignment = UIStackViewAlignmentCenter;
	all.spacing = 14;
	all.translatesAutoresizingMaskIntoConstraints = NO;
	[around addSubview:all];
	[NSLayoutConstraint activateConstraints:@[
		[all.centerXAnchor constraintEqualToAnchor:around.centerXAnchor], [all.centerYAnchor constraintEqualToAnchor:around.centerYAnchor],
		[all.widthAnchor constraintEqualToAnchor:around.widthAnchor constant:-80],
	]];
	return around;
}

- (UIView *)none_found
{
	UILabel *words = label(UIFontTextStyleBody, UIColor.secondaryLabelColor, 0);

	words.text = HKStore.shared.apps.count == 0 ? @"Loading…" : @"No Results";
	words.textAlignment = NSTextAlignmentCenter;
	return words;
}

- (void)first
{
	[self sources];
	[(HKSourcesPage *)self.navigationController.topViewController add];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)table
{
	(void)table;
	return (NSInteger)_shown.count;
}

- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section
{
	(void)table;
	return (NSInteger)_shown[(NSUInteger)section].count;
}

- (NSString *)tableView:(UITableView *)table titleForHeaderInSection:(NSInteger)section
{
	(void)table;
	return HKStore.shared.names[_sources[(NSUInteger)section]];
}

- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)path
{
	HKCell *cell = [table dequeueReusableCellWithIdentifier:@"app" forIndexPath:path];

	cell.app = _shown[(NSUInteger)path.section][(NSUInteger)path.row];
	return cell;
}

- (void)tableView:(UITableView *)table didSelectRowAtIndexPath:(NSIndexPath *)path
{
	HKAppPage *page = [HKAppPage new];

	page.app = _shown[(NSUInteger)path.section][(NSUInteger)path.row];
	[table deselectRowAtIndexPath:path animated:YES];
	[self.navigationController pushViewController:page animated:YES];
}
@end

/* ---- over Apple's */

static bool
show(void)
{
	for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
		UIWindow *window = [scene isKindOfClass:UIWindowScene.class] ? ((UIWindowScene *)scene).keyWindow : nil;

		if (window.rootViewController == nil) {
			continue;
		}
		UINavigationController *ours = [[UINavigationController alloc]
		    initWithRootViewController:[[HKListPage alloc] initWithStyle:UITableViewStyleInsetGrouped]];
		ours.navigationBar.prefersLargeTitles = YES;
		/* (a window of its own: whatever Apple's puts up or takes down stays under it) */
		static UIWindow *over;
		over = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
		over.rootViewController = ours;
		over.windowLevel = UIWindowLevelNormal + 1;
		[over makeKeyAndVisible];
		say(@"the page is up, %lu sources", (unsigned long)HKStore.shared.sources.count);
		return true;
	}
	return false;
}

__attribute__((constructor))
static void
sources_init(void)
{
	if (strcmp(getprogname(), "AppStore") != 0) {
		return;
	}
	[NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue
	    usingBlock:^(NSNotification *note) {
		static bool up;

		(void)note;
		if (!up) {
			up = show();
		}
	}];
}
