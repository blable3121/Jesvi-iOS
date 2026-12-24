/*
 * hakios-appd: installs the applications a computer sends (tools/app-installer) through /dev/hakios-drop
 * (drivers/board/drop_box.c), with Apple's own installer, the way Apple's mobile_installation_proxy asks it to.
 *
 *   hakios-appd                    waits for computers, for ever
 *   hakios-appd install FILE       an IPA that is on the phone already
 *   hakios-appd remove IDENTIFIER
 *
 * What a computer sends: "HKAPP1 BYTES NAME\n" as one piece, then the IPA's bytes. What it is told: "ready", "getting N %",
 * "installing N %", "done: NAME" or "failed: WHY".
 *
 * The Home Screen's Install IPA (sb_installer.m) asks over APPD_SOCKET for a file that is on the phone.
 *
 * For whoever works on the system itself, and only when it was started with drop_run=1: a file whose name begins with
 * "RUN " is a program; it is run as root with the words after that, and what it says goes into the log.
 */
#import <Foundation/Foundation.h>
#import <copyfile.h>
#import <dlfcn.h>
#import <errno.h>
#import <fcntl.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <pthread.h>
#import <signal.h>
#import <stdarg.h>
#import <stdio.h>
#import <spawn.h>
#import <stdlib.h>
#import <string.h>
#import <sys/mount.h>
#import <sys/socket.h>
#import <sys/stat.h>
#import <sys/sysctl.h>
#import <sys/un.h>
#import <sys/wait.h>
#import <unistd.h>

#include "appd.h"

#define NODE                    "/dev/hakios-drop"
#define PLACE                   "/private/var/mobile/Media/PublicStaging"       /* where Apple's puts them */
#define FILE_PLACE              PLACE "/hakios.ipa"
#define STORE_PLACE             PLACE "/hakios-store.ipa"
#define PROGRAM_PLACE           "/private/var/root/hakios-run"
#define RUN                     "RUN "
#define PIECE_MOST              (4u << 20)
#define HEADER                  "HKAPP1 "
#define HEADER_MOST             512
#define QUIET_READS             3               /* so many reads of 5 s with nothing: the computer is gone */
#define INSTALL_SECONDS         900

@interface NSObject (hakiosInstaller)
- (instancetype)initWithLegacyOptionsDictionary:(NSDictionary *)options;
+ (void)installApplication:(NSURL *)url consumeSource:(BOOL)consume options:(id)options
    legacyProgressBlock:(void (^)(NSDictionary *))progress completion:(void (^)(id result, NSError *error))completion;
+ (id)defaultWorkspace;
- (BOOL)uninstallApplication:(NSString *)identifier withOptions:(NSDictionary *)options;
@end

/* not in the SDK's headers */
extern int proc_pidpath(int pid, void *buffer, uint32_t size);

static int box = -1;
static pthread_mutex_t one_at_a_time = PTHREAD_MUTEX_INITIALIZER;

/* TO: the box, or a client of the socket, who gets lines */
static void
tell(int to, const char *format, ...)
{
	char words[168];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(words, sizeof(words), format, arguments);
	va_end(arguments);
	if (to >= 0 && to == box) {
		(void)write(box, words, strlen(words));
	} else if (to >= 0) {
		dprintf(to, "%s\n", words);
	}
	if (strchr(words, '%') == NULL) {       /* (not each step into the log) */
		printf("hakios-appd: %s\n", words);
		fflush(stdout);
	}
}

/* The innermost error is the one that says what is wrong. */
static NSString *
why(NSError *error)
{
	NSMutableString *all = [NSMutableString string];

	for (NSError *e = error; e != nil; e = e.userInfo[NSUnderlyingErrorKey]) {
		printf("hakios-appd: %s %ld: %s\n", e.domain.UTF8String, (long)e.code, e.userInfo.description.UTF8String);
		error = e;
	}
	fflush(stdout);
	[all appendFormat:@"%@ (%@ %ld)", error.localizedDescription, error.domain, (long)error.code];
	/* (the way to the computer takes ASCII: Apple's apostrophes are not) */
	return [all stringByApplyingTransform:@"Any-Latin; Latin-ASCII" reverse:NO] ?: all;
}

/* True once it is installed. */
static BOOL
install(NSString *path, int to)
{
	__block NSError *failed = nil;
	__block BOOL done = NO;
	dispatch_semaphore_t end = dispatch_semaphore_create(0);
	Class coordinator, options_class;
	id options;

	dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
	dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
	coordinator = objc_getClass("IXAppInstallCoordinator");
	options_class = objc_getClass("MIInstallOptions");
	if (![coordinator respondsToSelector:@selector(installApplication:consumeSource:options:legacyProgressBlock:completion:)] ||
	    ![options_class instancesRespondToSelector:@selector(initWithLegacyOptionsDictionary:)]) {
		tell(to, "failed: this iOS has no such installer");
		return NO;
	}
	options = [[options_class alloc] initWithLegacyOptionsDictionary:@{ @"AllowInstallLocalProvisioned": @YES }];
	tell(to, "installing 0 %%");
	[coordinator installApplication:[NSURL fileURLWithPath:path] consumeSource:YES options:options
	    legacyProgressBlock:^(NSDictionary *at) {
		NSNumber *percent = [at isKindOfClass:NSDictionary.class] ? at[@"PercentComplete"] : nil;

		if ([percent isKindOfClass:NSNumber.class]) {
			tell(to, "installing %d %%", percent.intValue);
		}
	} completion:^(id result, NSError *error) {
		(void)result;
		failed = error;
		done = error == nil;
		dispatch_semaphore_signal(end);
	}];
	if (dispatch_semaphore_wait(end, dispatch_time(DISPATCH_TIME_NOW, INSTALL_SECONDS * (int64_t)NSEC_PER_SEC)) != 0) {
		tell(to, "failed: Apple's installer did not answer in %d minutes", INSTALL_SECONDS / 60);
		return NO;
	}
	if (!done) {
		tell(to, "failed: %s", why(failed).UTF8String);
	}
	return done;
}

static bool
may_run(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "drop_run=1") != NULL;
}

/* A program of the one who works on this: kept until the next one, so that a program that stays has its file. */
static void
run(char *words)
{
	char *argv[24] = { "hakios-run" };
	int argc = 1, status = 0, error;
	extern char **environ;
	pid_t child;

	for (char *word = strtok(words, " "); word != NULL && argc < 23; word = strtok(NULL, " ")) {
		argv[argc++] = word;
	}
	(void)unlink(PROGRAM_PLACE);
	if (rename(FILE_PLACE, PROGRAM_PLACE) != 0 || chown(PROGRAM_PLACE, 0, 0) != 0 || chmod(PROGRAM_PLACE, 0755) != 0) {
		tell(box, "failed: %s", strerror(errno));
		return;
	}
	error = posix_spawn(&child, PROGRAM_PLACE, NULL, NULL, argv, environ);
	if (error != 0) {
		tell(box, "failed: %s", strerror(error));
		return;
	}
	(void)waitpid(child, &status, 0);
	tell(box, "done: it ended with %#x", status);
}

/* "HKAPP1 BYTES NAME\n": false: it is not that. */
static bool
header(const char *piece, ssize_t length, uint64_t *bytes, char name[128])
{
	char line[HEADER_MOST + 1];
	char *end;

	if (length < (ssize_t)sizeof(HEADER) || length > HEADER_MOST || memcmp(piece, HEADER, sizeof(HEADER) - 1) != 0) {
		return false;
	}
	memcpy(line, piece, (size_t)length);
	line[length] = 0;
	*bytes = strtoull(line + sizeof(HEADER) - 1, &end, 10);
	if (*end != ' ' || *bytes == 0) {
		return false;
	}
	end++;
	end[strcspn(end, "\r\n")] = 0;
	snprintf(name, 128, "%s", end);
	return true;
}

/* A file of its own, in a directory that is there; -1: why has been told. */
static int
new_file(uint64_t bytes)
{
	struct statfs room;
	int file;

	(void)mkdir(PLACE, 0755);
	(void)chown(PLACE, 501, 501);
	(void)unlink(FILE_PLACE);
	/* (twice: the IPA and what is in it) */
	if (statfs(PLACE, &room) == 0 && (uint64_t)room.f_bavail * room.f_bsize < 3 * bytes) {
		tell(box, "failed: the phone's storage is full");
		return -1;
	}
	file = open(FILE_PLACE, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
	if (file < 0) {
		tell(box, "failed: no file on the phone: %s", strerror(errno));
	} else {
		(void)fchown(file, 501, 501);
	}
	return file;
}

static void
serve(void)
{
	char *piece = malloc(PIECE_MOST), name[128] = "";
	uint64_t bytes = 0, got = 0;
	int file = -1, quiet = 0, percent = -1;

	for (;;) {
		const ssize_t n = read(box, piece, PIECE_MOST);
		uint64_t size;

		if (n < 0 && errno != EINTR) {
			printf("hakios-appd: " NODE ": %s\n", strerror(errno));
			fflush(stdout);
			sleep(5);
		}
		if (n <= 0) {
			if (file >= 0 && ++quiet >= QUIET_READS) {
				close(file);
				file = -1;
				(void)unlink(FILE_PLACE);
				tell(box, "failed: the computer stopped sending");
			}
			continue;
		}
		quiet = 0;
		/* (another computer's beginning, or the same one's again, in the middle of a file: never as long as what is left) */
		if ((file < 0 || (uint64_t)n != bytes - got) && header(piece, n, &size, name)) {
			if (file >= 0) {
				close(file);
			}
			bytes = size;
			got = 0;
			percent = -1;
			file = new_file(bytes);
			if (file >= 0) {
				tell(box, "getting 0 %%");
			}
			printf("hakios-appd: %s, %llu bytes\n", name, bytes);
			continue;
		}
		if (file < 0) {
			continue;                       /* (what still comes of a file that failed) */
		}
		if ((uint64_t)n > bytes - got || write(file, piece, (size_t)n) != n) {
			close(file);
			file = -1;
			(void)unlink(FILE_PLACE);
			tell(box, "failed: %s", (uint64_t)n > bytes - got ? "more came than was announced" : strerror(errno));
			continue;
		}
		got += (uint64_t)n;
		if ((int)(got * 100 / bytes) != percent) {
			percent = (int)(got * 100 / bytes);
			tell(box, "getting %d %%", percent);
		}
		if (got == bytes) {
			close(file);
			file = -1;
			if (strncmp(name, RUN, sizeof(RUN) - 1) == 0) {
				if (may_run()) {
					run(name + sizeof(RUN) - 1);
				} else {
					tell(box, "failed: not started with drop_run=1");
				}
				(void)unlink(FILE_PLACE);
				continue;
			}
			@autoreleasepool {
				pthread_mutex_lock(&one_at_a_time);
				const BOOL done = install(@FILE_PLACE, box);
				pthread_mutex_unlock(&one_at_a_time);
				if (done) {
					tell(box, "done: %s", name);
				}
			}
			(void)unlink(FILE_PLACE);
		}
	}
}

/* One request of the Home Screen's. */
static void
serve_client(int client)
{
	char path[MAXPATHLEN * 4] = "", line[1200] = "";
	const struct timeval patience = { 5, 0 };
	socklen_t size = sizeof(pid_t);
	pid_t pid = 0;
	size_t got = 0;

	(void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
	if (getsockopt(client, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) != 0 || proc_pidpath(pid, path, sizeof(path)) <= 0 ||
	    strcmp(path, APPD_CLIENT) != 0) {
		printf("hakios-appd: process %d is not served\n", pid);
		fflush(stdout);
		return;
	}
	while (got < sizeof(line) - 1 && strchr(line, '\n') == NULL) {
		const ssize_t n = read(client, line + got, sizeof(line) - 1 - got);

		if (n <= 0) {
			return;
		}
		got += (size_t)n;
	}
	line[strcspn(line, "\n")] = 0;
	if (strncmp(line, APPD_INSTALL, sizeof(APPD_INSTALL) - 1) != 0) {
		tell(client, "failed: no such request");
		return;
	}
	pthread_mutex_lock(&one_at_a_time);
	(void)mkdir(PLACE, 0755);
	(void)chown(PLACE, 501, 501);
	/* (a copy, which takes no room on APFS: Apple's installer uses up what it is given) */
	(void)unlink(STORE_PLACE);
	if (copyfile(line + sizeof(APPD_INSTALL) - 1, STORE_PLACE, NULL, COPYFILE_CLONE) != 0 || chown(STORE_PLACE, 501, 501) != 0) {
		tell(client, "failed: %s", strerror(errno));
	} else {
		@autoreleasepool {
			if (install(@STORE_PLACE, client)) {
				tell(client, "done");
			}
		}
		(void)unlink(STORE_PLACE);
	}
	pthread_mutex_unlock(&one_at_a_time);
}

static void *
serve_store(__unused void *nothing)
{
	struct sockaddr_un where = { .sun_family = AF_UNIX, .sun_path = APPD_SOCKET };
	const int listener = socket(AF_UNIX, SOCK_STREAM, 0);

	(void)unlink(APPD_SOCKET);
	if (listener < 0 || bind(listener, (struct sockaddr *)&where, sizeof(where)) != 0 || chmod(APPD_SOCKET, 0666) != 0 ||
	    listen(listener, 4) != 0) {
		printf("hakios-appd: " APPD_SOCKET ": %s\n", strerror(errno));
		fflush(stdout);
		return NULL;
	}
	for (;;) {
		const int client = accept(listener, NULL, NULL);

		if (client >= 0) {
			serve_client(client);
			close(client);
		} else if (errno != EINTR) {
			sleep(1);
		}
	}
}

int
main(int argc, char **argv)
{
	pthread_t store;

	signal(SIGPIPE, SIG_IGN);               /* (a client that has gone away) */
	@autoreleasepool {
		if (argc == 3 && strcmp(argv[1], "install") == 0) {
			const BOOL done = install(@(argv[2]), box);

			if (done) {
				tell(box, "done: %s", argv[2]);
			}
			return done ? 0 : 1;
		}
		if (argc == 3 && strcmp(argv[1], "remove") == 0) {
			dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
			const BOOL gone = [[objc_getClass("LSApplicationWorkspace") defaultWorkspace] uninstallApplication:@(argv[2]) withOptions:nil];

			tell(box, "%s: %s", argv[2], gone ? "removed" : "NOT removed");
			return gone ? 0 : 1;
		}
	}
	if (pthread_create(&store, NULL, serve_store, NULL) != 0) {
		printf("hakios-appd: no thread for the Home Screen\n");
	}
	for (int tries = 0; (box = open(NODE, O_RDWR | O_CLOEXEC)) < 0; tries++) {
		if (tries == 60) {
			printf("hakios-appd: " NODE ": %s: no applications from a computer\n", strerror(errno));
			fflush(stdout);
			pthread_join(store, NULL);
			return 1;
		}
		sleep(1);
	}
	serve();
	return 0;
}
