#pragma once
#import <objc/NSObject.h>
#import <CoreFoundation/CoreFoundation.h>
#define CFBridgingRelease(value) ((__bridge_transfer id)(value))
enum { NSUTF8StringEncoding = 4 };
@interface NSString : NSObject
- (instancetype)initWithBytes:(const void*)data length:(NSUInteger)length encoding:(NSUInteger)encoding;
- (const char*)UTF8String;
@end
@interface NSArray : NSObject
- (NSUInteger)countByEnumeratingWithState:(void*)state objects:(id __unsafe_unretained*)items count:(NSUInteger)count;
@end
@interface NSLocale : NSObject
+ (NSArray*)preferredLanguages;
@end
@interface NSURL : NSObject
+ (instancetype)fileURLWithFileSystemRepresentation:(const char*)path isDirectory:(BOOL)dir relativeToURL:(NSURL*)base;
@end
@interface NSError : NSObject
- (NSString*)localizedDescription;
@end
@interface NSFileManager : NSObject
+ (instancetype)defaultManager;
- (BOOL)trashItemAtURL:(NSURL*)url resultingItemURL:(NSURL**)result error:(NSError**)error;
@end
@interface NSBundle : NSObject
+ (instancetype)mainBundle;
- (NSString*)bundleIdentifier;
@end
@interface NSProcessInfo : NSObject
+ (instancetype)processInfo;
- (NSString*)processName;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id[])objects forKeys:(const id[])keys count:(NSUInteger)count;
@end
@interface NSMutableDictionary : NSDictionary
- (void)addEntriesFromDictionary:(NSDictionary*)values;
- (void)setObject:(id)object forKeyedSubscript:(id)key;
@end
@interface NSNumber : NSObject
+ (NSNumber*)numberWithBool:(BOOL)value;
@end
@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void*)bytes length:(NSUInteger)length;
- (const void*)bytes;
- (NSUInteger)length;
@end
