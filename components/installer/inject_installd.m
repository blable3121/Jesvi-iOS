/*
 * In installd: an application's signature taken as it says, not as Apple's servers and AMFI would have it. This kernel runs
 * what is signed by anyone (libkern/amfi/miniamfi.c), and there is no AMFI service here for libmis to ask, so that
 * installd would refuse every application. What it wants to know of one -- its identifier, its team, its entitlements, which
 * decide on its containers and groups -- is read out of the signature the application has.
 *
 * -[MICodeSigningVerifier performValidationWithError:] (InstalledContentLibrary) is the one place that all of installd asks.
 */
#import <Foundation/Foundation.h>
#import <fcntl.h>
#import <mach-o/fat.h>
#import <mach-o/loader.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <stdio.h>
#import <sys/mman.h>
#import <sys/stat.h>
#import <errno.h>
#import <string.h>
#import <unistd.h>

#include "resign.h"

@interface NSObject (hakiosInstaller)
- (id)bundle;
- (NSURL *)executableURL;
- (NSURL *)bundleURL;
- (NSString *)identifier;
- (instancetype)initWithSignerIdentity:(NSString *)identity signerOrganization:(NSString *)organization
    codeInfoIdentifier:(NSString *)identifier teamIdentifier:(NSString *)team signatureVersion:(NSNumber *)version
    entitlements:(NSDictionary *)entitlements signerType:(NSUInteger)type profileType:(NSUInteger)profile
    signingInfoSource:(NSUInteger)source launchWarningData:(NSData *)warning;
@end

/* MICodeSigningInfo's numbers: as installd fills them in for an application from the App Store */
#define SIGNER_APP_STORE        2
#define PROFILE_NONE            1
#define SOURCE_VERIFIED         2

#define MAGIC_SUPERBLOB         0xfade0cc0
#define MAGIC_DIRECTORY         0xfade0c02
#define MAGIC_ENTITLEMENTS      0xfade7171
#define DIRECTORY_WITH_TEAM     0x20200

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The text at AT of a blob of LENGTH bytes; nil if it has no end in there. */
static NSString *
text_at(const uint8_t *blob, uint32_t length, uint32_t at)
{
	const uint8_t *end = at != 0 && at < length ? memchr(blob + at, 0, length - at) : NULL;

	return end != NULL ? [[NSString alloc] initWithBytes:blob + at length:(NSUInteger)(end - blob) - at encoding:NSUTF8StringEncoding] : nil;
}

/* The signature of the 64-bit Mach-O in D (a file, mapped): where it is and how long; NULL: it has none. */
static const uint8_t *
signature_in(const uint8_t *d, size_t size, uint32_t *length)
{
	const struct mach_header_64 *header;
	size_t at = sizeof(*header);

	if (size >= 8 && be32(d) == FAT_MAGIC) {
		const uint32_t slices = be32(d + 4);

		for (uint32_t i = 0; i < slices && i < 16 && 8 + 20 * (size_t)(i + 1) <= size; i++) {
			const uint8_t *arch = d + 8 + 20 * i;
			const size_t offset = be32(arch + 8), bytes = be32(arch + 12);

			if (be32(arch) == CPU_TYPE_ARM64 && offset != 0 && offset < size && bytes <= size - offset) {
				return signature_in(d + offset, bytes, length);
			}
		}
		return NULL;
	}
	if (size < sizeof(*header) || *(const uint32_t *)(const void *)d != MH_MAGIC_64) {
		return NULL;
	}
	header = (const void *)d;
	for (uint32_t i = 0; i < header->ncmds && at + 16 <= size; i++) {
		const struct linkedit_data_command *c = (const void *)(d + at);

		if (c->cmdsize < 8 || c->cmdsize > size - at) {
			break;
		}
		if (c->cmd == LC_CODE_SIGNATURE && c->dataoff < size && c->datasize <= size - c->dataoff && c->datasize >= 12) {
			*length = c->datasize;
			return d + c->dataoff;
		}
		at += c->cmdsize;
	}
	return NULL;
}

static void
read_signature(const uint8_t *s, uint32_t size, NSString **team, NSDictionary **entitlements)
{
	uint32_t length, count;

	if (be32(s) != MAGIC_SUPERBLOB) {
		return;
	}
	length = MIN(be32(s + 4), size);
	count = be32(s + 8);
	for (uint32_t i = 0; i < count && i < 64 && 12 + 8 * (i + 1) <= length; i++) {
		const uint32_t at = be32(s + 12 + 8 * i + 4);
		const uint8_t *blob = s + at;
		uint32_t bytes;

		if (at > length || length - at < 8) {
			continue;
		}
		bytes = MIN(be32(blob + 4), length - at);
		if (be32(blob) == MAGIC_DIRECTORY && bytes >= 52 && be32(blob + 8) >= DIRECTORY_WITH_TEAM && *team == nil) {
			*team = text_at(blob, bytes, be32(blob + 48));
		} else if (be32(blob) == MAGIC_ENTITLEMENTS && bytes > 8) {
			NSDictionary *d = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:blob + 8 length:bytes - 8]
			    options:NSPropertyListImmutable format:NULL error:NULL];

			*entitlements = [d isKindOfClass:NSDictionary.class] ? d : *entitlements;
		}
	}
}

static BOOL
taken_as_it_is(id self, SEL cmd, NSError **error)
{
	NSObject *bundle = [self bundle];
	NSString *identifier = [bundle identifier], *team = nil;
	NSDictionary *entitlements = nil;
	NSObject *info;
	const char *path = [bundle executableURL].fileSystemRepresentation;
	const int fd = path != NULL ? open(path, O_RDONLY | O_CLOEXEC) : -1;
	struct stat st;
	Ivar kept = class_getInstanceVariable([self class], "_signingInfo");
	bool is_signed = false;

	(void)cmd;
	/* (the application with all that is in it, then each of its parts once more: those are right by then) */
	if ([bundle bundleURL] != nil) {
		const long pages = resign_tree([bundle bundleURL].fileSystemRepresentation);

		if (pages < 0) {
			printf("installd: %s: its signature does not fit and cannot be made to: %s\n", identifier.UTF8String, strerror(errno));
		} else if (pages > 0) {
			printf("installd: %s: %ld pages were not what was signed (decrypted): signed anew\n", identifier.UTF8String, pages);
		}
	}
	if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0) {
		void *d = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);

		if (d != MAP_FAILED) {
			uint32_t length = 0;
			const uint8_t *s = signature_in(d, (size_t)st.st_size, &length);

			is_signed = s != NULL;
			if (s != NULL) {
				read_signature(s, length, &team, &entitlements);
			}
			munmap(d, (size_t)st.st_size);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (team == nil) {
		team = @"HAKIOS0000";
	}
	if (entitlements == nil) {
		entitlements = @{ @"application-identifier": [NSString stringWithFormat:@"%@.%@", team, identifier] };
	}
	info = [[objc_getClass("MICodeSigningInfo") alloc] initWithSignerIdentity:@"Apple iPhone OS Application Signing"
	    signerOrganization:@"Apple Inc." codeInfoIdentifier:identifier teamIdentifier:team signatureVersion:@(DIRECTORY_WITH_TEAM)
	    entitlements:entitlements signerType:SIGNER_APP_STORE profileType:PROFILE_NONE signingInfoSource:SOURCE_VERIFIED
	    launchWarningData:nil];
	printf("installd: %s: %s, team %s, %lu entitlements: taken as it is\n", identifier.UTF8String,
	    is_signed ? "signed" : "NOT SIGNED", team.UTF8String, (unsigned long)entitlements.count);
	fflush(stdout);
	if (info == nil || kept == NULL) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"hakios.installd" code:1 userInfo:@{ NSLocalizedDescriptionKey:
			    @"MICodeSigningInfo is not what it was" }];
		}
		return NO;
	}
	object_setIvarWithStrongDefault(self, kept, info);
	return YES;
}

__attribute__((constructor)) static void
start(void)
{
	Class verifier = objc_getClass("MICodeSigningVerifier");
	Method method = verifier != Nil ? class_getInstanceMethod(verifier, sel_registerName("performValidationWithError:")) : NULL;

	if (method == NULL) {
		printf("installd: no -[MICodeSigningVerifier performValidationWithError:]: applications will be refused\n");
		return;
	}
	method_setImplementation(method, (IMP)taken_as_it_is);
}
