#pragma once

#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// Supply a private pasteboard to AppKit's table delegate without taking
// control of the mouse or changing the user's clipboard.
@interface TestDrag : NSObject
@property(strong) NSPasteboard* draggingPasteboard;
@property(assign) NSTableView* draggingSource;
@property NSPoint draggingLocation;
@end
@implementation TestDrag
@end
