// Exercise the same native table, callbacks and worker results as the log
// window. The fixture in build-macos.sh has a merge and enough rows to scroll.
#include "log/log_window.h"
#include "macos_controls.h"
#include "macos_drag.h"
#include "settings.h"
#include <cstdio>

namespace
{
struct controls
{
    NSSegmentedControl* strip = nil;
    NSSplitView* split = nil;
    NSTableView* commits = nil;
    NSTableView* files = nil;
    NSTextView* details = nil;
    NSSearchField* search = nil;
    NSTextField* status = nil;

    void find(NSView* view)
    {
        if (!strip && [view isKindOfClass:NSSegmentedControl.class])
            strip = (NSSegmentedControl*)view;
        if (!split && [view isKindOfClass:NSSplitView.class]) split = (NSSplitView*)view;
        if ([view isKindOfClass:NSTableView.class])
        {
            auto* table = (NSTableView*)view;
            if (table.numberOfColumns == tortilla::log_model::column_count)
                commits = table;
            else
                files = table;
            return;
        }
        if ([view isKindOfClass:NSTextField.class] &&
            [[(NSTextField*)view stringValue] containsString:@"revision(s) selected"])
            status = (NSTextField*)view;
        if ([view isKindOfClass:NSSearchField.class])
        {
            search = (NSSearchField*)view;
            return;
        }
        if ([view isKindOfClass:NSTextView.class] && ![(NSTextView*)view isEditable])
            details = (NSTextView*)view;
        for (NSView* child in view.subviews) find(child);
    }
};

bool drag_commit(NSTableView* table)
{
    auto* item = (NSPasteboardItem*)[table.dataSource tableView:table pasteboardWriterForRow:1];
    auto* type = [UTType typeWithMIMEType:@(tortilla::commits_type)].identifier;
    auto* text = [item stringForType:NSPasteboardTypeString];
    return text && [text isEqualToString:[item stringForType:type]] &&
           tortilla::parse_commits_payload(text.UTF8String).size() == 1;
}

bool drop_file(NSWindow* window, const std::filesystem::path& file)
{
    auto* drag = [TestDrag new];
    drag.draggingPasteboard = [NSPasteboard pasteboardWithUniqueName];
    [drag.draggingPasteboard writeObjects:@[ [NSURL fileURLWithPath:@(file.c_str())] ]];
    auto target = (id<NSDraggingDestination>)window;
    auto info = (id<NSDraggingInfo>)drag;
    bool ok =
        [target draggingEntered:info] == NSDragOperationCopy && [target performDragOperation:info];
    [drag.draggingPasteboard releaseGlobally];
    return ok;
}

bool move_tab(NSSegmentedControl* strip)
{
    if (strip.segmentCount != 2 || strip.selectedSegment != 1) return false;
    auto mouse = [&](NSEventType type, CGFloat x)
    {
        NSPoint p = [strip convertPoint:NSMakePoint(x * NSWidth(strip.bounds), NSMidY(strip.bounds))
                                 toView:nil];
        return [NSEvent mouseEventWithType:type
                                  location:p
                             modifierFlags:0
                                 timestamp:0
                              windowNumber:strip.window.windowNumber
                                   context:nil
                               eventNumber:1
                                clickCount:1
                                  pressure:1];
    };
    [NSApp postEvent:mouse(NSEventTypeLeftMouseUp, 0.25) atStart:YES];
    [strip mouseDown:mouse(NSEventTypeLeftMouseDown, 0.75)];
    return strip.selectedSegment == 0;
}

// The two lanes through this merge are blue and orange. Check for both in
// the actual Graph column, independent of pixel scale and window appearance.
bool painted_merge(NSTableView* table)
{
    bool blue = false, orange = false;
    for (int row = 1; row <= 3; ++row)
    {
        NSView* v = [table viewAtColumn:0 row:row makeIfNecessary:YES];
        if (!v) return false;
        auto* rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
        [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
        for (int y = 0; y < rep.pixelsHigh; ++y)
            for (int x = 0; x < rep.pixelsWide; ++x)
            {
                auto* c = [[rep colorAtX:x y:y] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
                if (c.alphaComponent < 0.7) continue;
                blue |= c.blueComponent - c.redComponent > 0.35;
                orange |= c.redComponent - c.blueComponent > 0.35;
            }
    }
    return blue && orange;
}
}  // namespace

int main(int argc, char** argv)
{
    @autoreleasepool
    {
        if (argc != 3) return 1;
        std::filesystem::path scratch = argv[1];
        tortilla::settings::get().use_file(scratch / "settings");
        auto ui = rap::ui::load(argc, argv, {.look = {.row_height = 20}});
        if (!ui || (*ui)->backend_name() != "cocoa") return 2;
        auto log = tortilla::log_window::open(**ui, (scratch / "history").string(), true);
        if (!log)
        {
            std::fprintf(stderr, "%s\n", log.error().c_str());
            return 3;
        }
        (*log)->show();
        int step = 0;
        CGFloat initial_height = 0;
        auto timeout = (*ui)->timer(15000, false,
                                    [&]
                                    {
                                        std::fprintf(stderr, "Timed out at log step %d\n", step);
                                        (*ui)->quit(4);
                                    });
        auto poll = (*ui)->timer(
            100, true,
            [&]
            {
                controls c;
                auto* window = NSApp.orderedWindows.firstObject;
                c.find(window.contentView);
                if (!c.split || !c.commits || !c.files || !c.details || !c.search) return;
                auto filter = [&](NSString* text)
                {
                    c.search.stringValue = text;
                    [NSNotificationCenter.defaultCenter
                        postNotificationName:NSControlTextDidChangeNotification
                                      object:c.search];
                    [c.search sendAction:c.search.action to:c.search.target];
                };
                switch (step)
                {
                case 0:
                {
                    if (c.commits.numberOfRows < 35 || c.commits.selectedRow != 1) return;
                    if (![c.details.string containsString:@"Merge topic"]) return;
                    if (!painted_merge(c.commits) || !(*ui)->save_snapshot(argv[2]))
                        return (*ui)->quit(5);
                    auto* git = [NSApp.mainMenu itemWithTitle:@"Git"].submenu;
                    if (![[git itemWithTitle:@"Commit…"].keyEquivalent isEqual:@"k"] ||
                        ![git itemWithTitle:@"Fetch"].enabled)
                        return (*ui)->quit(14);
                    auto* app = [NSApp.mainMenu itemAtIndex:0].submenu;
                    auto* settings = [app itemWithTitle:@"Settings…"];
                    if (![settings.keyEquivalent isEqual:@","] ||
                        settings.keyEquivalentModifierMask != NSEventModifierFlagCommand)
                        return (*ui)->quit(16);
                    for (NSMenuItem* menu in NSApp.mainMenu.itemArray)
                        if (menu.submenu != app && ([menu.submenu itemWithTitle:@"Settings..."] ||
                                                    [menu.submenu itemWithTitle:@"Settings…"]))
                            return (*ui)->quit(16);
                    if (!drag_commit(c.commits)) return (*ui)->quit(12);
                    initial_height = c.split.arrangedSubviews.firstObject.frame.size.height;
                    [c.split setPosition:initial_height - 28 ofDividerAtIndex:0];
                    [c.commits scrollRowToVisible:c.commits.numberOfRows - 1];
                    [c.commits selectRowIndexes:[NSIndexSet
                                                    indexSetWithIndex:c.commits.numberOfRows - 1]
                           byExtendingSelection:NO];
                    break;
                }
                case 1:
                    if (![c.details.string containsString:@"Root commit"] || !c.files.numberOfRows)
                        return;
                    if (c.split.arrangedSubviews.firstObject.frame.size.height >= initial_height)
                        return (*ui)->quit(11);
                    if (c.files.visibleRect.size.height < 20 || c.commits.visibleRect.origin.y <= 0)
                        return (*ui)->quit(6);
                    if (![NSApp.mainMenu performKeyEquivalent:command_key(window, @"f")] ||
                        !c.search.currentEditor)
                        return (*ui)->quit(9);
                    filter(@"Root commit");
                    break;
                case 2:
                    if (c.commits.numberOfRows != 2) return;
                    if (c.commits.selectedRow != 1) return (*ui)->quit(10);
                    filter(@"");
                    break;
                case 3:
                {
                    if (c.commits.numberOfRows < 35) return;
                    if (!drop_file(window, scratch / "history/root.txt")) return (*ui)->quit(7);
                    break;
                }
                case 4:
                    if (c.commits.numberOfRows != 2) return;
                    // The file hasn't changed at HEAD. Its first row is the working tree.
                    [c.commits selectRowIndexes:[NSIndexSet indexSetWithIndex:1]
                           byExtendingSelection:NO];
                    break;
                case 5:
                    if (c.commits.numberOfRows != 2 ||
                        ![c.details.string containsString:@"Root commit"])
                        return;
                    if (!move_tab(c.strip)) return (*ui)->quit(13);
                    if (![window performKeyEquivalent:command_key(window, @"w")] ||
                        (*log)->tabs().size() != 1)
                        return (*ui)->quit(8);
                    break;
                case 6:
                    if (c.commits.numberOfRows < 35 || ![c.details.string
                                                           containsString:@"Root commit"])
                        return;
                    // Drag below the old minimum. AppKit must keep both lists
                    // and the search field usable, and wrap the status.
                    [window setContentSize:NSMakeSize(659, 358)];
                    // AppKit updates the tables' visible rects on the next
                    // event loop turn, after enforcing the minimum size.
                    break;
                case 7:
                    if (NSWidth(c.search.bounds) < 100 || NSHeight(c.commits.visibleRect) < 40 ||
                        NSHeight(c.files.visibleRect) < 40 || NSHeight(c.status.bounds) < 28)
                    {
                        std::fprintf(stderr,
                                     "Log after resize: search %.0f, commits %.0f, "
                                     "files %.0f, status %.0f\n",
                                     NSWidth(c.search.bounds), NSHeight(c.commits.visibleRect),
                                     NSHeight(c.files.visibleRect), NSHeight(c.status.bounds));
                        return (*ui)->quit(15);
                    }
                    [window performClose:nil];
                    (*ui)->quit();
                    break;
                }
                ++step;
            });
        return (*ui)->run();
    }
}
