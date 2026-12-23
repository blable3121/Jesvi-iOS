/*
 * The list of known networks as this port keeps it: what wifid puts into its store and takes out of it, mirrored, and
 * written into a file of our own. Plain Foundation, so that the workbench can run it.
 */
#import <Foundation/Foundation.h>

@interface HakiosKnownList : NSObject
/* reads FILE, if there is one that can be read; what is broken counts as nothing */
- (instancetype)initWithFile:(NSString *)file;
- (NSUInteger)count;
- (id)objectForKey:(NSString *)key;
/* what the system's own store HAS, and what only we know: the system's word goes first, network by network */
- (NSDictionary *)mergedWith:(NSDictionary *)has;
/* OBJECT nil: the network is forgotten. YES: the list is another one now */
- (BOOL)setObject:(id)object forKey:(NSString *)key;
- (BOOL)addEntries:(NSDictionary *)entries;
- (BOOL)removeAll;
/* the file written anew, whole or not at all, for its owner alone; NO: it could not be (errno) */
- (BOOL)save;
@end
