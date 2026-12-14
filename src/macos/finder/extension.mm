#include "finder.h"
#include "service.h"
#import <AppKit/AppKit.h>
#import <FinderSync/FinderSync.h>
#include <notify.h>

static NSImage* artwork(NSString* name)
{
    NSURL* file = [NSBundle.mainBundle URLForResource:name withExtension:@"png"];
    return file ? [[NSImage alloc] initWithContentsOfURL:file] : nil;
}

@interface TortillaFinder : FIFinderSync <TortillaBadges>
@end

@implementation TortillaFinder
{
    NSXPCConnection* _connection;
    NSMutableDictionary<NSString*, NSURL*>* _visible;
    int _notification;
    NSInteger _nextTag;
    NSMutableDictionary<NSNumber*, NSArray*>* _commands;
}

- (instancetype)init
{
    if (!(self = [super init])) return nil;
    _visible = [NSMutableDictionary dictionary];
    FIFinderSyncController* controller = FIFinderSyncController.defaultController;
    controller.directoryURLs = [NSSet set];
    for (NSString* kind in @[@"clean", @"modified", @"conflicted", @"added"])
    {
        NSImage* image = artwork([@"tortilla-badge-" stringByAppendingString:kind]);
        if (image) [controller setBadgeImage:image label:kind.capitalizedString forBadgeIdentifier:kind];
    }

    _connection = [[NSXPCConnection alloc] initWithServiceName:serviceName];
    _connection.remoteObjectInterface = shellInterface();
    _connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(TortillaBadges)];
    _connection.exportedObject = self;
    [_connection resume];
    __weak TortillaFinder* weak = self;
    notify_register_dispatch(TORTILLA_REPOSITORIES_CHANGED, &_notification, dispatch_get_main_queue(),
                             ^(int) { [weak reloadRoots]; });
    [self reloadRoots];
    return self;
}

- (void)reloadRoots
{
    [[_connection remoteObjectProxy] repositories:^(NSArray<NSString*>* paths) {
        dispatch_async(dispatch_get_main_queue(), ^{
            NSMutableSet* roots = [NSMutableSet set];
            for (NSString* path in paths) [roots addObject:[NSURL fileURLWithPath:path isDirectory:YES]];
            FIFinderSyncController* controller = FIFinderSyncController.defaultController;
            if (![controller.directoryURLs isEqual:roots]) controller.directoryURLs = roots;
        });
    }];
}

- (void)requestBadgeIdentifierForURL:(NSURL*)url
{
    if (!url.isFileURL) return;
    _visible[url.path] = url;
    [self updateBadge:url retry:YES];
}

- (void)updateBadge:(NSURL*)url retry:(BOOL)retry
{
    [[_connection remoteObjectProxy] badgeForPath:url.path reply:^(NSString* badge) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_visible[url.path] != url) return;
            [FIFinderSyncController.defaultController setBadgeIdentifier:badge forURL:url];
            // The first request can start the cache before it knows which
            // paths to watch. Ask once more after the provider's 500ms memo.
            if (retry && !badge.length)
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                    if (self->_visible[url.path] == url) [self updateBadge:url retry:NO];
                });
        });
    }];
}

- (void)badgesChanged:(NSArray<NSString*>*)paths
{
    dispatch_async(dispatch_get_main_queue(), ^{
        for (NSString* path in paths.count ? paths : self->_visible.allKeys)
            if (NSURL* url = self->_visible[path]) [self updateBadge:url retry:NO];
    });
}

- (void)endObservingDirectoryAtURL:(NSURL*)url
{
    for (NSString* path in _visible.allKeys)
        if ([path.stringByDeletingLastPathComponent isEqual:url.path]) [_visible removeObjectForKey:path];
}

- (NSString*)toolbarItemName { return @"Tortilla"; }
- (NSString*)toolbarItemToolTip { return @"Git commands for this folder or selection"; }
- (NSImage*)toolbarItemImage
{
    return [NSImage imageWithSystemSymbolName:@"arrow.triangle.branch" accessibilityDescription:@"Tortilla"]
           ?: artwork(@"tortilla");
}

- (void)addItems:(NSArray<NSDictionary*>*)items toMenu:(NSMenu*)menu token:(NSUUID*)token
{
    menu.autoenablesItems = NO;
    BOOL separate = NO;
    for (NSDictionary* row in items)
    {
        if (!row.count)
        {
            separate = menu.numberOfItems > 0;
            continue;
        }
        if (separate) [menu addItem:NSMenuItem.separatorItem];
        separate = NO;
        NSMenuItem* item = [menu addItemWithTitle:row[@"title"] action:@selector(performCommand:) keyEquivalent:@""];
        item.target = self;
        item.enabled = [row[@"enabled"] boolValue];
        // Finder sends a copy of the item, losing its representedObject.
        item.tag = ++_nextTag;
        if (item.enabled && [row[@"id"] length] && ![row[@"children"] count])
            _commands[@(item.tag)] = @[token, row[@"id"], item.title];
        NSImage* icon = artwork(row[@"icon"]);
        icon.size = NSMakeSize(16, 16);
        item.image = icon;
        if ([row[@"children"] count])
        {
            item.submenu = [[NSMenu alloc] initWithTitle:item.title];
            [self addItems:row[@"children"] toMenu:item.submenu token:token];
        }
    }
}

- (NSMenu*)menuForMenuKind:(FIMenuKind)kind
{
    FIFinderSyncController* controller = FIFinderSyncController.defaultController;
    BOOL items = kind == FIMenuKindContextualMenuForItems || kind == FIMenuKindToolbarItemMenu;
    NSArray* selected = items ? controller.selectedItemURLs : nil;
    NSURL* target = controller.targetedURL;
    NSMenu* menu = [[NSMenu alloc] initWithTitle:@"Tortilla"];
    _commands = [NSMutableDictionary dictionary];
    if (selected.count || target.isFileURL)
    {
        NSArray* paths = selected.count ? [selected valueForKey:@"path"] : @[target.path];
        BOOL extended = (NSEvent.modifierFlags & NSEventModifierFlagShift) != 0;
        // Finder needs the menu synchronously. Bound the wait even if a
        // volume is unreachable or the service fails to start.
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSArray* rows;
        __block NSUUID* token;
        id<TortillaShell> shell = [_connection remoteObjectProxyWithErrorHandler:^(NSError* error) {
            NSLog(@"Tortilla menu: %@", error);
            dispatch_semaphore_signal(done);
        }];
        [shell menuForPaths:paths background:!selected.count extended:extended
                      reply:^(NSArray<NSDictionary*>* result, NSUUID* key) {
                          rows = result;
                          token = key;
                          dispatch_semaphore_signal(done);
                      }];
        if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)))
            [self addItems:rows toMenu:menu token:token];
    }
    if (kind == FIMenuKindToolbarItemMenu)
    {
        if (menu.numberOfItems) [menu addItem:NSMenuItem.separatorItem];
        [menu addItemWithTitle:@"Open Tortilla" action:@selector(openTortilla:) keyEquivalent:@""].target = self;
    }
    return menu.numberOfItems ? menu : nil;
}

- (void)performCommand:(NSMenuItem*)item
{
    NSArray* command = _commands[@(item.tag)];
    if (!item.tag)
    {
        // Some Finder hosts only forward title and action. Fail closed on
        // ambiguous labels (for instance two ignore submenus).
        for (NSArray* entry in _commands.allValues)
            if ([entry[2] isEqual:item.title])
            {
                if (command) return;
                command = entry;
            }
    }
    if (!command || ![command[2] isEqual:item.title]) return;
    [[_connection remoteObjectProxy] invoke:command[1] inMenu:command[0]];
}

- (void)openTortilla:(id)sender
{
    NSURL* app = NSBundle.mainBundle.bundleURL;
    for (int i = 0; i < 3; ++i) app = app.URLByDeletingLastPathComponent;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:app configuration:NSWorkspaceOpenConfiguration.configuration
                                    completionHandler:nil];
}

@end
