#pragma once
#import <Foundation/Foundation.h>

static NSString* const serviceName = @"org.tortilla.Tortilla.Finder.Shell";

// Only values from the shell provider cross the extension's sandbox boundary.
// The provider keeps the selection and resolves the action, never accepting
// an executable or command line over XPC.
@protocol TortillaShell
- (void)repositories:(void (^)(NSArray<NSString*>*))reply;
- (void)menuForPaths:(NSArray<NSString*>*)paths background:(BOOL)background extended:(BOOL)extended
               reply:(void (^)(NSArray<NSDictionary*>*, NSUUID*))reply;
- (void)invoke:(NSString*)item inMenu:(NSUUID*)menu;
- (void)badgeForPath:(NSString*)path reply:(void (^)(NSString*))reply;
@end

@protocol TortillaBadges
- (void)badgesChanged:(NSArray<NSString*>*)paths;
@end

static NSXPCInterface* shellInterface()
{
    NSXPCInterface* api = [NSXPCInterface interfaceWithProtocol:@protocol(TortillaShell)];
    [api setClasses:[NSSet setWithObjects:NSArray.class, NSDictionary.class, NSString.class, NSNumber.class, nil]
        forSelector:@selector(menuForPaths:background:extended:reply:) argumentIndex:0 ofReply:YES];
    return api;
}
