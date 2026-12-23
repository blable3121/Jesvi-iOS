/*
 * See known_list.h. The file: a binary property list, a dictionary with the store's own keys and values. There are
 * network names and access points in it, no passwords (those are the keychain's), and it is readable by root alone.
 */
#import "known_list.h"

#import <errno.h>
#import <fcntl.h>
#import <stdio.h>
#import <sys/stat.h>
#import <unistd.h>

/* more than this is not a list of networks */
#define FILE_MOST       (8u << 20)

@implementation HakiosKnownList {
	NSString *_file;
	NSMutableDictionary *_list;
}

- (instancetype)initWithFile:(NSString *)file
{
	if ((self = [super init]) != nil) {
		NSData *data = nil;
		struct stat st;
		id list = nil;

		_file = [file copy];
		if (stat(file.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= FILE_MOST) {
			data = [NSData dataWithContentsOfFile:file];
		}
		if (data != nil) {
			list = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:NULL error:NULL];
		}
		_list = [list isKindOfClass:NSDictionary.class] ? [list mutableCopy] : [NSMutableDictionary dictionary];
	}
	return self;
}

- (NSUInteger)count
{
	@synchronized (self) {
		return _list.count;
	}
}

- (id)objectForKey:(NSString *)key
{
	@synchronized (self) {
		return key != nil ? _list[key] : nil;
	}
}

- (NSDictionary *)mergedWith:(NSDictionary *)has
{
	@synchronized (self) {
		NSMutableDictionary *all = [_list mutableCopy];

		if ([has isKindOfClass:NSDictionary.class]) {
			[all addEntriesFromDictionary:has];
		}
		return all;
	}
}

- (BOOL)setObject:(id)object forKey:(NSString *)key
{
	@synchronized (self) {
		id before = key != nil ? _list[key] : nil;

		if (key == nil || object == before || [object isEqual:before]) {
			return NO;
		}
		if (object == nil) {
			[_list removeObjectForKey:key];
		} else {
			_list[key] = object;
		}
		return YES;
	}
}

- (BOOL)addEntries:(NSDictionary *)entries
{
	BOOL other = NO;

	if ([entries isKindOfClass:NSDictionary.class]) {
		for (NSString *key in entries) {
			other |= [self setObject:entries[key] forKey:key];
		}
	}
	return other;
}

- (BOOL)removeAll
{
	@synchronized (self) {
		const BOOL other = _list.count != 0;

		[_list removeAllObjects];
		return other;
	}
}

- (BOOL)save
{
	NSData *data;
	NSString *next = [_file stringByAppendingString:@".next"];
	const char *path = next.fileSystemRepresentation;
	int fd, error = 0;

	@synchronized (self) {
		/* (one thing in it that a property list cannot hold must not cost the rest) */
		NSMutableDictionary *good = [NSMutableDictionary dictionary];

		for (NSString *key in _list) {
			if ([NSPropertyListSerialization propertyList:_list[key] isValidForFormat:NSPropertyListBinaryFormat_v1_0]) {
				good[key] = _list[key];
			}
		}
		data = [NSPropertyListSerialization dataWithPropertyList:good format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
		if (data == nil) {
			errno = EINVAL;
			return NO;
		}
		(void)unlink(path);
		if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
			return NO;
		}
		if (write(fd, data.bytes, data.length) != (ssize_t)data.length || fsync(fd) != 0) {
			error = errno != 0 ? errno : EIO;
		}
		if (close(fd) != 0 && error == 0) {
			error = errno;
		}
		if (error == 0 && rename(path, _file.fileSystemRepresentation) != 0) {
			error = errno;
		}
		if (error != 0) {
			(void)unlink(path);
			errno = error;
			return NO;
		}
		return YES;
	}
}
@end
